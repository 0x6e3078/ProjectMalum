#pragma once
/* Halt/restart quiesce for the Pi 5 DMA masters (NVMe, both RP1 xHCIs, RP1 GEM).
 *
 * Boot-arg malum_quiesce (default 1): 0 publishes nothing and leaves shutdown exactly as before. */

namespace malum::shutdown {

/* Turn the quiesce on: the patched halt_all_cpus() then calls it before PSCI SYSTEM_OFF / SYSTEM_RESET.
 * Also publishes `MalumPi5Quiesce` under IOResources with an IOPlatformHaltRestartAction priority, for
 * kernels whose halt_all_cpus() still runs that list. */
bool register_quiesce() noexcept;

} // namespace malum::shutdown
