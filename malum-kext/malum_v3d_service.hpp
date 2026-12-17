#pragma once
/* RavynV3DAccelerator (IOService) + IOAccelV3DUserClient (IOUserClient). */

#include <stdint.h>

namespace ravyn::v3d_svc {

bool can_access_scanout() noexcept;
bool register_service() noexcept;
void update_perf_stats() noexcept;

}  // namespace ravyn::v3d_svc
