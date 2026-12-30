// SPDX-License-Identifier: MIT
#pragma once
#include "vma2_kpi.hpp"
namespace malum::rk3588_hdmi {
/* hpd_optional: start the picture although the board never reports a monitor. */
void start_display(bool hpd_optional) noexcept;
void stop_display() noexcept;

struct BackBuffer {
    uint64_t ticket, phys, bytes;
    uint32_t plane, width, height, stride;
};
IOReturn reserve_back(uint64_t swap, BackBuffer &back) noexcept;
// Only after revocation or eviction. Keep the reservation through frame start.
IOReturn release_back(uint64_t ticket, bool show) noexcept;
IOReturn wait_swap(uint64_t previous, uint32_t timeout_us, uint64_t *out) noexcept;
} // namespace malum::rk3588_hdmi
