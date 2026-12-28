#pragma once
/* Makes NVRAM variables survive a restart: PI5NVRAM.BIN on the startup disk's FAT boot partition
 * (nvram_store.hpp) under the in-memory bank of nvram_controller.cpp.
 *
 * Variables come back once the startup disk is known and before it is mounted, so every process sees them.
 * Kernel code that reads NVRAM earlier does not, which is why boot-args and the SIP setting stay with the
 * image (nvram_vars.hpp). malum_nvram_store=0 leaves all of this out. */

#include <stdint.h>

namespace malum {
struct IOService;
}

namespace malum::nvram {

/* Opens the store on the disk of BSD device `root_name` and restores its variables. Later changes are written
 * by save(). `service` gets the MalumNVRAMStore property: "on" or why not. Does nothing once a store is open.
 * Not from a work loop. */
void attach_store(const char *root_name, IOService *service) noexcept;

/* The bank macOS just synced. Writes it if a variable changed since the last write; does nothing without a
 * store. A write waits while the boot partition is in use, because a file system there could give the file's
 * clusters to another file at any moment, and for a second after the last write: the save thread then calls
 * save_again(). The caller serializes calls and keeps `bank` stable. */
void save(const uint8_t *bank, uint32_t bytes) noexcept;

/* Before the power goes: the last write, if one is waiting, and none after it. Serialized with save(). */
void finish_saving(const uint8_t *bank, uint32_t bytes) noexcept;

} // namespace malum::nvram
