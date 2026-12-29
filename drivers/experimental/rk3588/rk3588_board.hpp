// SPDX-License-Identifier: MIT
#pragma once
/* What rk3588_entry.cpp needs from the kernel entry of each board. */

namespace malum::rk3588 {

/* Boot thread, before macOS looks for its disk */
void start_drivers() noexcept;
/* The last step before the board goes off or restarts. After a panic it can come with interrupts masked. */
void stop_drivers() noexcept;

} // namespace malum::rk3588
