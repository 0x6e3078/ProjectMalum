#pragma once
/* Halt/restart quiesce for the Pi 5 DMA masters (NVMe, both RP1 xHCIs, RP1 GEM).
 *
 * Boot-arg malum_quiesce (default 1): 0 publishes nothing and leaves shutdown exactly as before. */

namespace ravyn::shutdown {

/* Publish `MalumPi5Quiesce` under IOResources with an IOPlatformHaltRestartAction priority. XNU
 * calls its callPlatformFunction() from the halt/restart path while drivers are still running,
 * before the patched halt_all_cpus() issues PSCI SYSTEM_OFF / SYSTEM_RESET. */
bool register_quiesce() noexcept;

} // namespace ravyn::shutdown
