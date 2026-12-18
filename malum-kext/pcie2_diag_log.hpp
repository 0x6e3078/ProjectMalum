#pragma once

namespace ravyn::pcie2diag {

/* Log the PCIe2 (RP1 link) root-complex control, timeout, link and AER registers, tagged with
 * `when`. Reads only. Skipped with boot-arg malum_pcie2_diag=0 (default 1). */
void log_state(const char *when) noexcept;

} // namespace ravyn::pcie2diag
