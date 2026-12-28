#pragma once
/* From Pectin PR #22 (github.com/Cosmo/pectin/pull/22) by Jeff Geerling, MIT, extended from USB drives to any
 * startup disk. Raw sector access through the IOBlockStorageDriver of the startup disk, for the keystore. */

#include <stdint.h>

#include "vma2_kpi.hpp"

namespace malum::apple_block {

/* A disk held by its driver object, valid until that object goes inactive. */
struct Disk {
    IORegistryEntry *driver;
    uint32_t block_size;
    uint64_t total_blocks;
};

/* Fills `disk` (and retains the driver) from an IOBlockStorageDriver and its whole-disk IOMedia. */
bool open(IORegistryEntry *driver, const IORegistryEntry *whole, Disk &disk) noexcept;
/* Synchronous; not from a driver's own completion or work-loop thread. */
bool read(const Disk &disk, uint64_t lba, uint32_t nblks, void *buf) noexcept;
bool write(const Disk &disk, uint64_t lba, uint32_t nblks, const void *buf) noexcept;
bool sync_cache(const Disk &disk) noexcept;

} // namespace malum::apple_block
