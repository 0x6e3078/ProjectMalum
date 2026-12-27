#pragma once
/* Clean-room BCM2712 PCIe1 x1 Root Complex & NVMe 1.4+ Native Block Storage Driver
 * (`MalumPi5NVMe`) for Project Malum (macOS 27.2.1 on Raspberry Pi 5).
 *
 * Uses BCM2712's hardware-verified 64 GiB inbound DMA setup (platform::configure_bcm2712_inbound_dma),
 * explicit ARM64 cache maintenance on host block buffers, uncached Admin/IO SQ/CQ rings,
 * SMART/Health telemetry, TRIM/DSM, HMB capability reporting, and CSTS.CFS reset recovery.
 */

#include "irq_wait.hpp"
#include "nvme_smart.hpp"
#include <stdint.h>

namespace malum::nvme {

struct ControllerInfo {
    bool online;
    uint8_t pcie_gen;
    uint8_t pcie_width;
    uint16_t pcie_mps;
    uint16_t pcie_mrrs;
    bool pcie_ext_tag;
    uint8_t pcie_aspm;
    uint16_t vendor_id;
    uint16_t device_id;
    uint32_t nvme_version;
    uint32_t sector_bytes;
    uint64_t total_blocks;
    uint32_t max_transfer_bytes;
    uint32_t hmpre_pages;
    uint32_t hmmin_pages;
    uint32_t hmminds_pages;
    uint16_t hmmaxd;
    uint64_t hmb_bytes; /* host memory buffer actually enabled */
    uint8_t npss;
    uint8_t apsta;
    bool supports_trim;
    bool supports_vwc;
    char model[41];
    char serial[21];
    char firmware[9];
    SmartHealth smart;
};

bool register_nvme() noexcept;
/* With malum_nvme_irq=1, I/O waits sleep until the drive's MSI-X interrupt instead of polling. */
bool enable_interrupt() noexcept;
WaitStats wait_stats() noexcept;
struct TailStats {
    uint32_t chunk_bytes;
    uint32_t fg_grace_us;
    uint32_t bg_fg_window;
    uint64_t split_reqs;
    uint64_t split_chunks;
    uint64_t fg_read_signals;
    uint64_t bg_throttled;
    uint64_t bg_promoted;
};
TailStats tail_stats() noexcept;
void root_device_resolved() noexcept;
bool is_online() noexcept;
void query_info(ControllerInfo &out) noexcept;
bool trim_range(uint64_t start_lba, uint32_t block_count) noexcept;
void poll_smart(uint32_t now_ms) noexcept;
bool read_temperature_millic(uint32_t *out_millic) noexcept;
/* Halt/restart path only: CC.SHN normal shutdown, bounded wait for CSTS.SHST complete. The
 * driver stays offline afterwards. Returns true when the controller reported completion. */
bool shutdown_notify() noexcept;

} // namespace malum::nvme
