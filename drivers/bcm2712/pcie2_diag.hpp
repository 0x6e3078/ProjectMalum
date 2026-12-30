#pragma once
/* Read-only snapshot of the BCM2712 PCIe2 root complex (the link to RP1).
 *
 * Everything here only reads. The template takes any type with `uint32_t rd32(uint32_t) const`, so
 * the kext passes a wrapper that has no write method at all and the host test passes a fake
 * register file. Offsets are the BCM2712 RC register block, the same layout pcie_bcm2712.cpp
 * programs for PCIe1. The root port's own configuration space is the first 4 KiB of that block.
 * All reads are 32-bit and aligned; 16-bit fields are taken out of the containing dword. */
#include <stdint.h>

namespace malum::pcie2diag {

/* Controller registers. */
inline constexpr uint32_t kMiscCtrl = 0x4008u;
inline constexpr uint32_t kCfgRetryTimeout = 0x405cu; /* config-request retry (CRS) timeout */
inline constexpr uint32_t kPcieStatus = 0x4068u;
inline constexpr uint32_t kMiscCtrl1 = 0x40a0u;
inline constexpr uint32_t kUbusCtrl = 0x40a4u;
inline constexpr uint32_t kUbusTimeout = 0x40a8u;
inline constexpr uint32_t kQosMap0 = 0x4164u;
inline constexpr uint32_t kQosMap1 = 0x4168u;
inline constexpr uint32_t kAxiIntfCtrl = 0x416cu;
inline constexpr uint32_t kAxiReadErrorData = 0x4170u;

inline constexpr uint32_t kStatusPhyLinkUp = 1u << 4;
inline constexpr uint32_t kStatusDlActive = 1u << 5;
/* UBUS_CTRL: with both set, a failed outbound access gets no error reply on the CPU bus and the
 * read returns AXI_READ_ERROR_DATA instead. PCIe1's start sets both (pcie_bringup_bcm2712.cpp). */
inline constexpr uint32_t kUbusReplyErrDis = 1u << 13;
inline constexpr uint32_t kUbusReplyDecErrDis = 1u << 19;

/* Type 1 (bridge) configuration header of the root port. */
inline constexpr uint32_t kCfgCmdStatus = 0x04u;
inline constexpr uint32_t kCfgBusNumbers = 0x18u;
inline constexpr uint32_t kCfgIoSecStatus = 0x1cu; /* secondary status in bits 31:16 */
inline constexpr uint32_t kCfgCapPtr = 0x34u;
inline constexpr uint32_t kStatusCapList = 1u << 20; /* in the command/status dword */
/* Error bits in a PCI status word (primary or secondary): master data parity error (8),
 * signaled target abort (11), received target abort (12), received master abort (13),
 * signaled/received system error (14), detected parity error (15). */
inline constexpr uint16_t kPciStatusErrMask = 0xf900u;

inline constexpr uint8_t kCapIdPcie = 0x10u;
inline constexpr uint16_t kExtCapIdAer = 0x0001u;
inline constexpr uint32_t kCfgSpaceEnd = 0x1000u;
inline constexpr uint32_t kExtCapStart = 0x100u;

/* Offsets inside the PCI Express capability. */
inline constexpr uint32_t kPcieDevCtlSta = 0x08u; /* status in 31:16 */
inline constexpr uint32_t kPcieLnkCtlSta = 0x10u;
inline constexpr uint32_t kPcieRootCtl = 0x1cu;
inline constexpr uint32_t kPcieRootSta = 0x20u;
/* Device status: correctable (0), non-fatal (1), fatal (2), unsupported request (3) detected. */
inline constexpr uint16_t kDevStaErrMask = 0x000fu;

/* Offsets inside the AER extended capability. */
inline constexpr uint32_t kAerUncorStatus = 0x04u;
inline constexpr uint32_t kAerUncorMask = 0x08u;
inline constexpr uint32_t kAerUncorSeverity = 0x0cu;
inline constexpr uint32_t kAerCorStatus = 0x10u;
inline constexpr uint32_t kAerCorMask = 0x14u;
inline constexpr uint32_t kAerCapCtl = 0x18u;
inline constexpr uint32_t kAerRootCmd = 0x2cu;
inline constexpr uint32_t kAerRootStatus = 0x30u;
inline constexpr uint32_t kAerSourceId = 0x34u;

/* Bounds for the list walks, so a corrupt or looping list cannot hang boot. A standard list
 * holds at most (256 - 64) / 4 entries; an extended one at most (4096 - 256) / 4. */
inline constexpr uint32_t kMaxCaps = 48u;
inline constexpr uint32_t kMaxExtCaps = 960u;

/* Offset of the standard capability `id`, or 0. */
template <class Regs> uint32_t find_cap(const Regs &r, uint8_t id) noexcept {
    const uint32_t cmdsta = r.rd32(kCfgCmdStatus);
    if (cmdsta == 0xffffffffu || (cmdsta & kStatusCapList) == 0u) return 0u;
    uint32_t p = r.rd32(kCfgCapPtr) & 0xfcu;
    for (uint32_t n = 0u; n < kMaxCaps && p >= 0x40u; ++n) {
        const uint32_t hdr = r.rd32(p);
        if ((hdr & 0xffu) == id) return p;
        p = (hdr >> 8) & 0xfcu;
    }
    return 0u;
}

/* Offset of the extended capability `id`, or 0. Each header holds the ID in bits 15:0 and the
 * next offset in bits 31:20; an all-zero or all-ones header ends the list. */
template <class Regs> uint32_t find_ext_cap(const Regs &r, uint16_t id) noexcept {
    uint32_t p = kExtCapStart;
    for (uint32_t n = 0u; n < kMaxExtCaps; ++n) {
        const uint32_t hdr = r.rd32(p);
        if (hdr == 0u || hdr == 0xffffffffu) return 0u;
        if ((hdr & 0xffffu) == id) return p;
        const uint32_t next = (hdr >> 20) & 0xffcu;
        if (next < kExtCapStart || next >= kCfgSpaceEnd || next == p) return 0u;
        p = next;
    }
    return 0u;
}

struct Snapshot {
    /* controller */
    uint32_t misc_ctrl, cfg_retry_timeout, status, misc_ctrl1, ubus_ctrl, ubus_timeout;
    uint32_t qos0, qos1, axi_intf_ctrl, axi_read_error_data;
    /* bridge header */
    uint32_t cmd_status, bus_numbers, io_sec_status;
    /* PCI Express capability (pcie_cap == 0 when absent) */
    uint32_t pcie_cap, dev_ctl_sta, lnk_ctl_sta, root_ctl, root_sta;
    /* AER (aer_cap == 0 when absent) */
    uint32_t aer_cap, uncor_status, uncor_mask, uncor_severity, cor_status, cor_mask, aer_cap_ctl;
    uint32_t root_err_cmd, root_err_status, err_source_id;
};

template <class Regs> Snapshot take(const Regs &r) noexcept {
    Snapshot s{};
    s.misc_ctrl = r.rd32(kMiscCtrl);
    s.cfg_retry_timeout = r.rd32(kCfgRetryTimeout);
    s.status = r.rd32(kPcieStatus);
    s.misc_ctrl1 = r.rd32(kMiscCtrl1);
    s.ubus_ctrl = r.rd32(kUbusCtrl);
    s.ubus_timeout = r.rd32(kUbusTimeout);
    s.qos0 = r.rd32(kQosMap0);
    s.qos1 = r.rd32(kQosMap1);
    s.axi_intf_ctrl = r.rd32(kAxiIntfCtrl);
    s.axi_read_error_data = r.rd32(kAxiReadErrorData);
    s.cmd_status = r.rd32(kCfgCmdStatus);
    s.bus_numbers = r.rd32(kCfgBusNumbers);
    s.io_sec_status = r.rd32(kCfgIoSecStatus);
    s.pcie_cap = find_cap(r, kCapIdPcie);
    if (s.pcie_cap != 0u) {
        s.dev_ctl_sta = r.rd32(s.pcie_cap + kPcieDevCtlSta);
        s.lnk_ctl_sta = r.rd32(s.pcie_cap + kPcieLnkCtlSta);
        s.root_ctl = r.rd32(s.pcie_cap + kPcieRootCtl);
        s.root_sta = r.rd32(s.pcie_cap + kPcieRootSta);
    }
    s.aer_cap = find_ext_cap(r, kExtCapIdAer);
    if (s.aer_cap != 0u) {
        s.uncor_status = r.rd32(s.aer_cap + kAerUncorStatus);
        s.uncor_mask = r.rd32(s.aer_cap + kAerUncorMask);
        s.uncor_severity = r.rd32(s.aer_cap + kAerUncorSeverity);
        s.cor_status = r.rd32(s.aer_cap + kAerCorStatus);
        s.cor_mask = r.rd32(s.aer_cap + kAerCorMask);
        s.aer_cap_ctl = r.rd32(s.aer_cap + kAerCapCtl);
        s.root_err_cmd = r.rd32(s.aer_cap + kAerRootCmd);
        s.root_err_status = r.rd32(s.aer_cap + kAerRootStatus);
        s.err_source_id = r.rd32(s.aer_cap + kAerSourceId);
    }
    return s;
}

constexpr bool link_up(const Snapshot &s) noexcept {
    return (s.status & (kStatusPhyLinkUp | kStatusDlActive)) == (kStatusPhyLinkUp | kStatusDlActive);
}

/* True when a dead or misbehaving RP1 would give all-ones reads rather than a bus error that the
 * CPU takes as an SError. */
constexpr bool error_replies_suppressed(const Snapshot &s) noexcept {
    return (s.ubus_ctrl & (kUbusReplyErrDis | kUbusReplyDecErrDis)) ==
           (kUbusReplyErrDis | kUbusReplyDecErrDis);
}

/* Any error the root port has latched: primary or secondary status error bits, device status
 * error bits, or a non-zero AER status register. */
constexpr bool errors_latched(const Snapshot &s) noexcept {
    const auto primary = static_cast<uint16_t>(s.cmd_status >> 16);
    const auto secondary = static_cast<uint16_t>(s.io_sec_status >> 16);
    const auto devsta = static_cast<uint16_t>(s.dev_ctl_sta >> 16);
    return (primary & kPciStatusErrMask) != 0u || (secondary & kPciStatusErrMask) != 0u ||
           (s.pcie_cap != 0u && (devsta & kDevStaErrMask) != 0u) ||
           (s.aer_cap != 0u && (s.uncor_status != 0u || s.cor_status != 0u || s.root_err_status != 0u));
}

} // namespace malum::pcie2diag
