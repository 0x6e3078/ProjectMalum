#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
#include <stdint.h>

namespace ravyn {
struct IOService;
namespace rp1 {
// The firmware has already enumerated the single endpoint on PCIe2.
// All consumers use its translated BAR1.
void initialize() noexcept;
uint64_t base() noexcept;
IOService *provider() noexcept;
} // namespace rp1
} // namespace ravyn
