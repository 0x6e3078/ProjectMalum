#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Startup drive selection for Raspberry Pi 5 (macOS 27.2.1 vma2).
 *
 * The Pi firmware loads config.txt, cmdline.txt and kernel_2712.img from the FAT boot partition
 * of the drive it booted from and hands its flattened device tree (FDT) to Stage-1 in x0.
 * Stage-1 records that FDT's address in the Apple device tree (/chosen "firmware-fdt" =
 * <u64 pa, u64 size>, malum_pack.py). This module reads two facts from it:
 *
 *   1. /chosen "bootargs": the firmware copies cmdline.txt from that same boot partition into it.
 *      When `root=PARTUUID=<GPT unique partition GUID>` is present, it is installed as /chosen
 *      "root-matching" ({IOProviderClass=IOMedia, IOPropertyMatch={UUID=<GUID>}}), which XNU's
 *      IOFindBSDRoot evaluates before rd=, so root is chosen by GPT identity instead of BSD unit
 *      order.
 *   2. /chosen/bootloader "boot-mode" (Raspberry Pi BOOT_ORDER codes: 1 SD, 4 USB-MSD, 6 NVMe):
 *      the transport the firmware booted from. Without a recorded partition this keeps disks on
 *      other transports from being published before root, so the legacy rd=disk0sN still names
 *      the boot drive.
 *
 * With malum_netdisk=2 (netdisk.hpp) the startup transport is the network disk, whatever the
 * firmware booted from.
 *
 * Boot-arg `malum_bootdev=0` (default 1) disables deterministic root selection and disk deferral.
 */

#include <stddef.h>
#include <stdint.h>

namespace malum {
struct OSDictionary;
}

namespace malum::bootdev {

enum class Transport : uint8_t { Unknown = 0, Sd, Usb, Nvme, Net, Other };

/* Stage 1 (before any storage driver publishes a disk): read the firmware FDT and, if the boot
 * partition records the startup partition, install /chosen "root-matching". */
void init() noexcept;

/* True if deterministic root selection is active (malum_bootdev != 0). */
bool is_enabled() noexcept;

/* Bit i: the firmware FDT shows RP1 USB host i enabled, in host mode, with the MSI-X -> MIP0 wiring
 * the Apple USB path routes (rp1_interrupts.hpp). Reads its own bounded FDT copy, so it is safe to call
 * from PCI matching before init(). From Pectin PR #19 by Cosmo. */
unsigned usb_interrupts() noexcept;

/* The firmware FDT routes PCIe1's MSIs to MIP1 as rp1_interrupts.hpp expects. From Pectin b4afe8d by Cosmo. */
bool pcie1_msi() noexcept;

/* True if cmdline.txt on the boot partition named the startup partition (root=PARTUUID=...). */
bool has_recorded_root() noexcept;

/* Firmware boot transport inferred from /chosen/bootloader "boot-mode". */
Transport boot_transport() noexcept;

/* PCIe1 link speed limit (1..3) from "max-link-speed" on /axi/pcie@1000110000 in the firmware
 * FDT, which config.txt sets with dtparam=pciex1_gen=<1..3>. 0 when the tree did not say
 * (FDT unread, malum_bootdev=0, or an out-of-range value). From Pectin PR #10 by Jeff Geerling. */
uint32_t pcie1_link_speed() noexcept;

/* Board MAC the firmware wrote into ethernet@100000 (local-mac-address, else mac-address) in its
 * FDT. False when the tree was not read (malum_bootdev=0) or had neither property. From Pectin. */
bool ethernet_mac(uint8_t out_mac[6]) noexcept;

/* cmdline.txt as the firmware passed it (/chosen "bootargs"), "" when the tree was not read. For
 * settings a user edits on the boot partition without repacking the kernel's own boot-args. */
const char *firmware_cmdline() noexcept;

/* One big-endian cell 1..3, else 0 ("not given"). */
constexpr uint32_t pcie_link_speed_cell(const uint8_t *cell, uint32_t size) noexcept {
    if (!cell || size != 4u) return 0u;
    const uint32_t v =
        (uint32_t(cell[0]) << 24) | (uint32_t(cell[1]) << 16) | (uint32_t(cell[2]) << 8) | cell[3];
    return v >= 1u && v <= 3u ? v : 0u;
}

/* True if this 128-byte-or-larger GPT partition entry is the recorded startup partition
 * (same unique partition GUID, Apple APFS partition type). */
bool entry_is_recorded_root(const uint8_t *gpt_entry) noexcept;

/* Pre-root publication policy for a storage driver. `has_apfs`: the disk's GPT has an Apple
 * APFS partition; `holds_recorded_root`: one of its entries satisfies entry_is_recorded_root().
 * Returns true if the disk may be published before IOFindBSDRoot resolves root (as the startup
 * disk); false means the driver publishes it with the other disks (publish_other_disks()), as
 * does every disk that comes after root. Logs the reason. */
bool publish_before_root(Transport transport, bool has_apfs, bool holds_recorded_root,
                         const char *who) noexcept;

/* The same IOMedia matching dictionary that was installed as /chosen "root-matching" (retained,
 * caller releases), or nullptr if no startup partition is recorded. `label` gets a printable
 * description ("PARTUUID=<GUID>"). */
OSDictionary *copy_root_media_matching(char *label, size_t label_len) noexcept;

/* After root is resolved (`root_id`: root_resolved()): wait on an own thread until APFS has
 * mounted the startup volume, then set /chosen "boot-uuid" to its volume group UUID. Set late
 * on purpose: before IOFindBSDRoot it would select the root device. */
void publish_boot_uuid(uint64_t root_id) noexcept;

/* After root is resolved: call `publish`, which publishes all disks but the startup disk, once the
 * startup disk's Data volume is mounted. For the volumes with its keys (xART, iSCPreboot, Hardware)
 * macOS's apfs_boot_util takes any APFS container on a partition of the iSC type, whatever disk it is
 * on, and IOKit hands it the newest one first. So a second Malum drive that appears before that wins
 * over the startup disk. A Mac has only one such partition. Data is mounted after these volumes. */
void publish_other_disks(uint64_t root_id, void (*publish)()) noexcept;

/* After IOFindBSDRoot: looks up the IOMedia that became root (`root_name`, e.g. "disk1s3"),
 * logs it and checks it against the recorded partition. Returns its registry entry ID (0 if not
 * found). */
uint64_t root_resolved(const char *root_name) noexcept;

/* After IOFindBSDRoot: whether root is on the drive with this registry entry ID. publish_before_root() can't tell: it
 * may let more than one disk through. */
bool root_is_on(uint64_t drive_id, const char *root_name) noexcept;

} // namespace malum::bootdev
