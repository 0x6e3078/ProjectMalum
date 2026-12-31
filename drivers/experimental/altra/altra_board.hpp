// SPDX-License-Identifier: MIT
#pragma once
/* What altra_entry.cpp needs from the board's own file. */

namespace malum::altra {

/* Before the kernel looks for its startup disk */
void start_drivers() noexcept;

/* Before the machine is switched off or restarted, with the file systems unmounted */
void stop_drivers() noexcept;

} // namespace malum::altra
