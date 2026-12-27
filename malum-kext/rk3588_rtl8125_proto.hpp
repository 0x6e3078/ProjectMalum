#pragma once
/* Pure Radxa ROCK 5B (RK3588 pcie@fe190000) + Realtek RTL8125B 2.5GbE protocol helpers.
 * Shared by rk3588_rtl8125.cpp (freestanding AArch64 kext) and C++20 host unit tests.
 *
 * Hardware map verified against ROCK 5B DTB (u-boot-inindev-v2025.10-rock5b.bin / rk3588-rock-5b.dts):
 *   pcie@fe190000 (pcie2x1l1, domain 4, bus-range 0x40..0x4f, Gen2 x1):
 *     dbi    = 0x0a41000000 (size 0x400000, unrolled iATU at +0x300000)
 *     apb    = 0x00fe190000 (size 0x010000, PCIE_CLIENT_LTSSM_STATUS at +0x0300)
 *     config = 0x00f4000000 (size 0x100000)
 *     mmio32 = CPU 0x00f4200000 -> PCI 0x00f4200000 (size 0x00e00000)
 *     mmio64 = CPU 0x0a00000000 -> PCI 0x0040000000 (size 0x40000000)
 *
 * Register offsets and descriptor bits verified against Linux drivers/net/ethernet/realtek/r8169_main.c
 * and U-Boot drivers/net/rtl8169.c for RTL8125B (PCI 10ec:8125).
 */

#include <stddef.h>
#include <stdint.h>

namespace malum::rk3588_rtl8125 {

/* RK3588 pcie@fe190000 (pcie2x1l1 -> onboard RTL8125B 2.5GbE) physical windows. */
inline constexpr uint64_t kPcieDbiPhys = 0x0A41000000ULL;
inline constexpr uint64_t kPcieAtuPhys = kPcieDbiPhys + 0x300000ULL;
inline constexpr uint64_t kPcieApbPhys = 0x00FE190000ULL;
inline constexpr uint64_t kPcieCfgPhys = 0x00F4000000ULL;
inline constexpr uint64_t kPcieCfgSize = 0x00010000ULL; /* 64 KiB single-BDF CFG0 window */

inline constexpr uint64_t kPcieMmio32Cpu = 0x00F4200000ULL;
inline constexpr uint64_t kPcieMmio32Pci = 0x00F4200000ULL;
inline constexpr uint64_t kPcieMmio32Size = 0x00E00000ULL;

inline constexpr uint64_t kPcieMmio64Cpu = 0x0A00000000ULL;
inline constexpr uint64_t kPcieMmio64Pci = 0x0040000000ULL;
inline constexpr uint64_t kPcieMmio64Size = 0x40000000ULL;

inline constexpr uint32_t kPcieClientLtssmStatus = 0x0300u;
inline constexpr uint32_t kPcieLtssmLinkUpMask = 0x00030000u; /* SMLH_LINK_UP | RDLH_LINK_UP */
inline constexpr uint32_t kPcieLtssmStateMask = 0x0000003Fu;
inline constexpr uint32_t kPcieLtssmStateL0 = 0x00000011u;

/* Synopsys DesignWare PCIe unrolled outbound iATU registers (stride 0x200 per region). */
inline constexpr uint32_t kAtuRegionStride = 0x0200u;
inline constexpr uint32_t kAtuCtrl1 = 0x00u;
inline constexpr uint32_t kAtuCtrl2 = 0x04u;
inline constexpr uint32_t kAtuLowerBase = 0x08u;
inline constexpr uint32_t kAtuUpperBase = 0x0Cu;
inline constexpr uint32_t kAtuLowerLimit = 0x10u;
inline constexpr uint32_t kAtuLowerTarget = 0x14u;
inline constexpr uint32_t kAtuUpperTarget = 0x18u;
inline constexpr uint32_t kAtuUpperLimit = 0x20u;
inline constexpr uint32_t kAtuTypeMem = 0x0u;
inline constexpr uint32_t kAtuTypeCfg0 = 0x4u;
inline constexpr uint32_t kAtuEnable = 1u << 31;

/* PCI standard config header offsets and Realtek RTL8125 IDs. */
inline constexpr uint32_t kPciRegVidDid = 0x00u;
inline constexpr uint32_t kPciRegCmd = 0x04u;
inline constexpr uint32_t kPciRegPrimaryBus = 0x18u;
inline constexpr uint32_t kPciRegBar2Lo = 0x18u;
inline constexpr uint32_t kPciRegBar2Hi = 0x1Cu;
inline constexpr uint16_t kPciCmdMemEnable = 0x0002u;
inline constexpr uint16_t kPciCmdBusMaster = 0x0004u;
inline constexpr uint16_t kPciCmdIntxDisable = 0x0400u;
inline constexpr uint16_t kVendorRealtek = 0x10ECu;
inline constexpr uint16_t kDeviceRtl8125 = 0x8125u;
inline constexpr uint64_t kRtl8125MmioSize = 0x4000u; /* 16 KiB BAR2 register window */

/* Realtek RTL8125B MMIO register offsets. */
inline constexpr uint32_t kRegMac0 = 0x00u;
inline constexpr uint32_t kRegCsiData = 0x64u;
inline constexpr uint32_t kRegCsiAccess = 0x68u;
inline constexpr uint32_t kCsiFlag = 1u << 31;
inline constexpr uint32_t kCsiBytes = 0xF000u;
inline constexpr uint32_t kPciDevCtl = 0x78u;
inline constexpr uint32_t kPciDevCtlRelaxedOrder = 1u << 4;
inline constexpr uint32_t kPciDevCtlNoSnoop = 1u << 11;
inline constexpr uint32_t kRegMac4 = 0x04u;
inline constexpr uint32_t kRegMar0 = 0x08u;
inline constexpr uint32_t kRegMar4 = 0x0Cu;
inline constexpr uint32_t kRegTxDescLo = 0x20u;
inline constexpr uint32_t kRegTxDescHi = 0x24u;
inline constexpr uint32_t kRegChipCmd = 0x37u;
inline constexpr uint32_t kRegIntrMask8125 = 0x38u;
inline constexpr uint32_t kRegIntrStatus8125 = 0x3Cu;
inline constexpr uint32_t kRegTxConfig = 0x40u;
inline constexpr uint32_t kRegRxConfig = 0x44u;
inline constexpr uint32_t kRegCfg9346 = 0x50u;
inline constexpr uint32_t kRegPhyStatus = 0x6Cu;
inline constexpr uint32_t kRegTxPoll8125 = 0x90u;
inline constexpr uint32_t kRegGphyOcp = 0xB8u;
inline constexpr uint32_t kRegRxMaxSize = 0xDAu;
inline constexpr uint32_t kRegCPlusCmd = 0xE0u;
inline constexpr uint32_t kRegRxDescLo = 0xE4u;
inline constexpr uint32_t kRegRxDescHi = 0xE8u;
inline constexpr uint32_t kRegMaxTxPktSize = 0xECu;
inline constexpr uint32_t kRegMac0Bkp = 0x19E0u;
inline constexpr uint32_t kRegRssCtrl8125 = 0x4500u;

/* ChipCmd (0x37, 8-bit) */
inline constexpr uint8_t kCmdTxEnb = 0x04u;
inline constexpr uint8_t kCmdRxEnb = 0x08u;
inline constexpr uint8_t kCmdReset = 0x10u;

/* Cfg9346 (0x50, 8-bit) */
inline constexpr uint8_t kCfg9346Lock = 0x00u;
inline constexpr uint8_t kCfg9346Unlock = 0xC0u;

/* TxPoll_8125 (0x90, 16-bit) */
inline constexpr uint16_t kTxPollNpq = 0x0001u;

/* TxConfig (0x40, 32-bit): InterFrameGap=3 (<<24), TX_DMA_BURST=7 (<<8). */
inline constexpr uint32_t kTxConfigDefault = (3u << 24) | (7u << 8);
inline constexpr uint32_t kTxConfigXidMask = 0x7CF00000u;

/* RxConfig (0x44, 32-bit) */
inline constexpr uint32_t kRcrAcceptAllPhys = 0x00000001u;
inline constexpr uint32_t kRcrAcceptMyPhys = 0x00000002u;
inline constexpr uint32_t kRcrAcceptMulticast = 0x00000004u;
inline constexpr uint32_t kRcrAcceptBroadcast = 0x00000008u;
inline constexpr uint32_t kRcrRxDmaBurstMax = 7u << 8;
inline constexpr uint32_t kRcrPauseSlotOn = 1u << 11;
inline constexpr uint32_t kRcrFetchDflt8125 = 8u << 27;

/* CPlusCmd (0xE0, 16-bit) */
inline constexpr uint16_t kCPlusRxChkSum = 0x0020u;
inline constexpr uint16_t kCPlusRxVlan = 0x0040u;

/* MaxTxPacketSize (0xEC, 8-bit): units of 128 bytes (0x3B = 7552 B, standard jumbo-safe limit). */
inline constexpr uint8_t kMaxTxPktSizeDefault = 0x3Bu;

/* GPHY_OCP (0xB8, 32-bit) internal PHY indirect access (Linux r8169_main.c). */
inline constexpr uint32_t kOcpArFlag = 1u << 31;
inline constexpr uint16_t kOcpPhyBmcr = 0xA400u;     /* MII reg 0: BMCR */
inline constexpr uint16_t kOcpPhyBmsr = 0xA402u;     /* MII reg 1: BMSR */
inline constexpr uint16_t kOcpPhyId1 = 0xA404u;      /* MII reg 2: PHYSID1 (0x001c) */
inline constexpr uint16_t kOcpPhyId2 = 0xA406u;      /* MII reg 3: PHYSID2 */
inline constexpr uint16_t kOcpPhyAdv = 0xA408u;      /* MII reg 4: ADVERTISE (10/100 + PAUSE) */
inline constexpr uint16_t kOcpPhyCtrl1000 = 0xA412u; /* MII reg 9: CTRL1000 (1000BASE-T adv) */
inline constexpr uint16_t kOcpPhy2500Adv = 0xA5D4u;  /* MDIO_AN_10GBT_CTRL (2500BASE-T adv) */

inline constexpr uint16_t kBmcrAnEnable = 0x1000u;
inline constexpr uint16_t kBmcrPowerDown = 0x0800u;
inline constexpr uint16_t kBmcrAnRestart = 0x0200u;
inline constexpr uint16_t kAdv10_100FullPause = 0x0DE1u;
inline constexpr uint16_t kAdv1000FullHalf = 0x0300u;
inline constexpr uint16_t kAdv2500Full = 0x0080u;

/* PHYstatus (0x6C, 16-bit on RTL8125) */
inline constexpr uint16_t kPhyFullDup = 0x0001u;
inline constexpr uint16_t kPhyLinkStatus = 0x0002u;
inline constexpr uint16_t kPhy10Mbps = 0x0004u;
inline constexpr uint16_t kPhy100Mbps = 0x0008u;
inline constexpr uint16_t kPhy1000MbpsF = 0x0010u;
inline constexpr uint16_t kPhy2500MbpsF = 0x0400u;

/* Ring geometry (each 256 * 16 B = 4 KiB, 256-byte aligned inside one 16 KiB host page). */
inline constexpr uint32_t kRxRingSize = 256u;
inline constexpr uint32_t kTxRingSize = 256u;
inline constexpr uint32_t kRxBufSize = 2048u;
inline constexpr uint32_t kTxMaxSegs = 16u;
inline constexpr uint32_t kNapiBatchMax = 64u;
inline constexpr uint32_t kEthHdrLen = 14u;
inline constexpr uint32_t kEthFcsLen = 4u;
inline constexpr uint32_t kEthMaxFrameLen = 1522u; /* 1500 MTU + 14 HDR + 4 VLAN + 4 FCS */

/* Legacy 16-byte RTL8169/8125 DMA descriptor (used when RSS/desc-v3 is disabled). */
struct alignas(16) RtlDesc {
    volatile uint32_t opts1;
    volatile uint32_t opts2;
    volatile uint32_t addr_lo;
    volatile uint32_t addr_hi;
};
static_assert(sizeof(RtlDesc) == 16u, "RTL8125 legacy DMA descriptor must be 16 bytes");
static_assert((kRxRingSize & (kRxRingSize - 1u)) == 0u, "RX ring size must be a power of two");
static_assert((kTxRingSize & (kTxRingSize - 1u)) == 0u, "TX ring size must be a power of two");

inline constexpr uint32_t kDescOwn = 1u << 31;
inline constexpr uint32_t kDescRingEnd = 1u << 30;
inline constexpr uint32_t kDescFirstFrag = 1u << 29;
inline constexpr uint32_t kDescLastFrag = 1u << 28;
inline constexpr uint32_t kRxDescResErr = 1u << 21;
inline constexpr uint32_t kRxDescLenMask = 0x3FFFu;
inline constexpr uint32_t kTxDescLenMask = 0xFFFFu;

struct PhyLink {
    bool up;
    uint32_t speed_mbps;
    bool full_duplex;
    bool hw_fault;
};

constexpr bool ltssm_link_up(uint32_t ltssm_status) noexcept {
    return (ltssm_status & kPcieLtssmLinkUpMask) == kPcieLtssmLinkUpMask &&
           (ltssm_status & kPcieLtssmStateMask) == kPcieLtssmStateL0;
}

constexpr uint32_t atu_cfg0_target(uint8_t bus, uint8_t dev, uint8_t fn) noexcept {
    return (static_cast<uint32_t>(bus) << 24) | ((static_cast<uint32_t>(dev) & 0x1Fu) << 19) |
           ((static_cast<uint32_t>(fn) & 0x7u) << 16);
}

constexpr bool is_supported_rtl8125_id(uint32_t vid_did) noexcept {
    return (vid_did & 0xFFFFu) == kVendorRealtek && ((vid_did >> 16) & 0xFFFFu) == kDeviceRtl8125;
}

/* Decode a PCI memory BAR (32-bit or 64-bit). Rejects I/O BARs, reserved types, and zero base. */
constexpr bool decode_pci_mem_bar(uint32_t bar_lo, uint32_t bar_hi, uint64_t &out_pci_addr) noexcept {
    if (bar_lo == 0xFFFFFFFFu || (bar_lo & 0x1u) != 0u) return false;
    const uint32_t mem_type = (bar_lo >> 1) & 0x3u;
    uint64_t addr = 0ULL;
    if (mem_type == 0x0u) {
        addr = static_cast<uint64_t>(bar_lo & ~0xFu);
    } else if (mem_type == 0x2u) {
        addr = (static_cast<uint64_t>(bar_hi) << 32) | static_cast<uint64_t>(bar_lo & ~0xFu);
    } else {
        return false;
    }
    if (addr == 0ULL) return false;
    out_pci_addr = addr;
    return true;
}

/* Translate a PCI bus address assigned to BAR2 inside pcie@fe190000's DTB ranges to a CPU PA. */
constexpr uint64_t pci_bar_to_cpu_pa(uint64_t pci_addr, uint64_t size) noexcept {
    if (size == 0ULL || pci_addr > (~0ULL - size)) return 0ULL;
    if (pci_addr >= kPcieMmio32Pci && (pci_addr - kPcieMmio32Pci) + size <= kPcieMmio32Size) {
        return kPcieMmio32Cpu + (pci_addr - kPcieMmio32Pci);
    }
    if (pci_addr >= kPcieMmio64Pci && (pci_addr - kPcieMmio64Pci) + size <= kPcieMmio64Size) {
        return kPcieMmio64Cpu + (pci_addr - kPcieMmio64Pci);
    }
    return 0ULL;
}

constexpr uint32_t build_rx_config(bool promisc) noexcept {
    uint32_t rcr = kRcrFetchDflt8125 | kRcrPauseSlotOn | kRcrRxDmaBurstMax | kRcrAcceptBroadcast |
                   kRcrAcceptMulticast | kRcrAcceptMyPhys;
    if (promisc) rcr |= kRcrAcceptAllPhys;
    return rcr;
}

constexpr PhyLink decode_phy_status(uint16_t raw) noexcept {
    if (raw == 0xFFFFu) return {false, 0u, false, true};
    if ((raw & kPhyLinkStatus) == 0u) return {false, 0u, false, false};
    if ((raw & kPhy2500MbpsF) != 0u) return {true, 2500u, true, false};
    if ((raw & kPhy1000MbpsF) != 0u) return {true, 1000u, true, false};
    if ((raw & kPhy100Mbps) != 0u) return {true, 100u, (raw & kPhyFullDup) != 0u, false};
    if ((raw & kPhy10Mbps) != 0u) return {true, 10u, (raw & kPhyFullDup) != 0u, false};
    return {true, 1000u, (raw & kPhyFullDup) != 0u, false};
}

constexpr uint32_t encode_rx_desc_opts1(uint32_t buf_len, bool is_ring_end) noexcept {
    return kDescOwn | (is_ring_end ? kDescRingEnd : 0u) | (buf_len & kRxDescLenMask);
}

/* Validate a completed RX descriptor and strip the 4-byte Ethernet FCS. */
constexpr bool decode_rx_desc(uint32_t opts1, uint32_t max_frame_len, uint32_t &out_frame_len) noexcept {
    if ((opts1 & kDescOwn) != 0u) return false;
    if ((opts1 & (kDescFirstFrag | kDescLastFrag)) != (kDescFirstFrag | kDescLastFrag)) return false;
    if ((opts1 & kRxDescResErr) != 0u) return false;
    const uint32_t raw_len = opts1 & kRxDescLenMask;
    if (raw_len < kEthHdrLen + kEthFcsLen) return false;
    const uint32_t frame_len = raw_len - kEthFcsLen;
    if (frame_len > max_frame_len) return false;
    out_frame_len = frame_len;
    return true;
}

constexpr uint32_t encode_tx_desc_opts1(uint32_t seg_len, bool is_first, bool is_last,
                                        bool is_ring_end) noexcept {
    uint32_t opts1 = kDescOwn | (seg_len & kTxDescLenMask);
    if (is_first) opts1 |= kDescFirstFrag;
    if (is_last) opts1 |= kDescLastFrag;
    if (is_ring_end) opts1 |= kDescRingEnd;
    return opts1;
}

constexpr bool is_valid_ocp_reg(uint16_t reg) noexcept {
    return reg != 0u && (reg & 0x1u) == 0u;
}

constexpr uint32_t encode_gphy_ocp_read(uint16_t reg) noexcept {
    return static_cast<uint32_t>(reg & 0xFFFEu) << 15;
}

constexpr uint32_t encode_gphy_ocp_write(uint16_t reg, uint16_t val) noexcept {
    return kOcpArFlag | (static_cast<uint32_t>(reg & 0xFFFEu) << 15) | static_cast<uint32_t>(val);
}

constexpr bool is_valid_unicast_mac(const uint8_t mac[6]) noexcept {
    if (!mac) return false;
    if ((mac[0] & 0x01u) != 0u) return false; /* reject multicast/broadcast (also rejects ff:ff:ff:ff:ff:ff) */
    return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0u;
}

/* Deterministic IEEE 802 locally-administered unicast fallback for ROCK 5B units with blank RTL8125B eFuse. */
constexpr void fill_fallback_mac(uint8_t out_mac[6]) noexcept {
    out_mac[0] = 0x02u; /* locally administered, unicast */
    out_mac[1] = 0x52u; /* 'R' */
    out_mac[2] = 0x4Bu; /* 'K' */
    out_mac[3] = 0x35u;
    out_mac[4] = 0x88u;
    out_mac[5] = 0x01u;
}

} // namespace malum::rk3588_rtl8125
