// SPDX-License-Identifier: MIT
/* Which drive macOS may start from, for a driver that asks (boot_device.hpp). The payload names the startup volume in the device tree
 * ("root-matching", altra_boot_data.py), so a drive only has to be there in time. */

#include "boot_device.hpp"
#include "device_memory.hpp"
#include "vma2_kpi.hpp"

namespace malum::bootdev {

/* UEFI does not say which partition the loader came from. */
bool entry_is_recorded_root(const uint8_t *) noexcept {
    return false;
}

bool publish_before_root(Transport, bool has_apfs, bool, const char *who) noexcept {
    klog("[MALUM-ALTRA] '%s' %s\n", who, has_apfs ? "has an APFS partition" : "has no APFS partition");
    return true; /* read-only, and the only drive: there is nothing to hold it back for */
}

} // namespace malum::bootdev
