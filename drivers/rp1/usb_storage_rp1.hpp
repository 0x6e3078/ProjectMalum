#pragma once
/* Clean-room USB Mass Storage (Bulk-Only Transport / SCSI-10 & SCSI-16) Block Storage
 * Driver (`MalumUSBStorage`) for Project Malum (macOS 27.2.1 on Raspberry Pi 5 RP1 xHCI).
 *
 * Hot-unplug lifecycle, BOT framing, reset recovery, and deferred root publication
 * ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 */

#include "usb_attachment.hpp"
#include <stddef.h>
#include <stdint.h>

namespace malum {
struct IORegistryEntry;
struct IOService;
} // namespace malum

namespace malum::usb_stor {

struct BulkDeviceConfig;
using BulkXferFn = bool (*)(const BulkDeviceConfig &port, bool dir_in, void *buf, uint32_t len,
                            uint32_t *got_out) noexcept;
using RecoverFn = bool (*)(const BulkDeviceConfig &port, bool dir_in) noexcept;
/* BOT Reset Recovery (USB MSC BOT 1.0 §5.3.4). Returns false if the class reset itself failed. */
using ResetRecoveryFn = bool (*)(const BulkDeviceConfig &port) noexcept;

struct BulkDeviceConfig {
    IOService *host;
    void *transport_ctx;
    const Attachment *owner;
    Attachment::Ticket ticket;

    // Check after taking the controller lock, before touching the reusable context.
    bool connected() const noexcept { return owner && owner->permitsTransport(ticket); }

    BulkXferFn bulk_xfer;
    RecoverFn recover_stall;
    ResetRecoveryFn reset_recovery;
    uint16_t vid;
    uint16_t pid;
    uint32_t max_xfer_bytes;
    uint8_t hc_idx;
    uint8_t slot_id;
    uint8_t proto;
    bool is_superspeed;
};

/* Attaching a transport goes through bot::Probe (usb_bulk_storage.hpp), which the xHCI
 * worker drives until the unit is ready. */
void detach_slot(uint8_t hc_idx, uint8_t slot_id) noexcept;

/* Called once IOFindBSDRoot has resolved the root device. Disks that attached before that
 * point as the startup disk are published as "Internal" (non-removable, non-ejectable);
 * deferred and hot-plugged disks are published as "External" (removable, ejectable). */
void root_device_resolved() noexcept;

} // namespace malum::usb_stor
