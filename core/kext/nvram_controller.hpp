#pragma once
/* NVRAM controller for the Pi 5. macOS publishes the IONVRAM resource only once a controller has registered,
 * and Apple's VM drivers such as AppleVPBootPolicy wait for it. In Apple's VMs that is AppleVirtIONVRAM.
 * Ported from Pectin (github.com/Cosmo/pectin, 342ff47) by Cosmo. */

#include <stddef.h>
#include <stdint.h>

namespace malum::nvram {

/* True if [offset, offset + length) is a non-empty range inside a bank of `size` bytes. */
constexpr bool in_bank(uint64_t offset, uint64_t length, uint64_t size) noexcept {
    return length != 0 && offset < size && length <= size - offset;
}

/* Registers the controller once; malum_nvram=0 leaves it out. */
bool register_controller() noexcept;

/* After IOFindBSDRoot, before the root file system is mounted: brings saved variables back. */
void root_device_resolved(const char *root_name) noexcept;

/* Saves the bank once more; for the save thread. */
void save_again() noexcept;

/* Halt and restart, with every file system unmounted: writes what is waiting, then no more. */
void quiesce() noexcept;

} // namespace malum::nvram
