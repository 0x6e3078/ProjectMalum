// SPDX-License-Identifier: MIT
#pragma once
namespace malum::rk3588_hdmi {
/* hpd_optional: start the picture although the board never reports a monitor. */
void start_display(bool hpd_optional) noexcept;
void stop_display() noexcept;
} // namespace malum::rk3588_hdmi
