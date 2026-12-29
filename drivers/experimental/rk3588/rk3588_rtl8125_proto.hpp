// SPDX-License-Identifier: MIT AND ISC AND BSD-4-Clause
#pragma once
/* Pure RK3588 DWC PCIe (pcie@fe190000) + Realtek RTL8125B 2.5GbE protocol, ring, and PHY helpers.
 * Shared by rk3588_rtl8125.cpp (freestanding AArch64 kext) and C++20 host unit tests.
 *
 * Hardware references:
 *   - Rockchip RK3588 TRM (Synopsys DWC PCIe2x1l1 @ 0xFE190000 / DBI 0x0A41000000, unrolled iATU)
 *   - Radxa ROCK 5B DTB (rk3588-rock-5b.dts, dual MIT/GPL-2.0): pcie@fe190000 ranges
 *   - Realtek RTL8125 MMIO register offsets, CSI/OCP indirect registers, and init sequence
 *     verified against OpenBSD sys/dev/pci/if_rgereg.h and sys/dev/pci/if_rge.c (ISC License):
 *
 *       Copyright (c) 2019, 2020, 2025, 2026 Kevin Lo <kevlo@openbsd.org>
 *
 *       Permission to use, copy, modify, and distribute this software for any
 *       purpose with or without fee is hereby granted, provided that the above
 *       copyright notice and this permission notice appear in all copies.
 *
 *       THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *       WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *       MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *       ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *       WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *       ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *       OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 *   - Legacy 16-byte DMA descriptor layout (struct rl_desc) and RX/TX command/status bits
 *     verified against OpenBSD sys/dev/ic/rtl81x9reg.h and sys/dev/ic/re.c (BSD-4-Clause):
 *
 *       Copyright (c) 1997, 1998-2003 Bill Paul <wpaul@windriver.com>. All rights reserved.
 *       (See THIRD_PARTY_NOTICES.md for the full four-clause BSD notice.)
 */

#include <stddef.h>
#include <stdint.h>

#include "rk3588_eth_mac.hpp"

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

/* Realtek RTL8125B MMIO register offsets (OpenBSD if_rgereg.h). */
inline constexpr uint32_t kRegMac0 = 0x00u;         /* RGE_MAC0 */
inline constexpr uint32_t kRegMac4 = 0x04u;         /* RGE_MAC4 */
inline constexpr uint32_t kRegMar0 = 0x08u;         /* RGE_MAR0 */
inline constexpr uint32_t kRegMar4 = 0x0Cu;         /* RGE_MAR4 */
inline constexpr uint32_t kRegTxDescAddrLo = 0x20u; /* RGE_TXDESC_ADDR_LO */
inline constexpr uint32_t kRegTxDescAddrHi = 0x24u; /* RGE_TXDESC_ADDR_HI */
inline constexpr uint32_t kRegCmd = 0x37u;          /* RGE_CMD */
inline constexpr uint32_t kRegImr = 0x38u;          /* RGE_IMR */
inline constexpr uint32_t kRegIsr = 0x3Cu;          /* RGE_ISR */
inline constexpr uint32_t kRegTxCfg = 0x40u;        /* RGE_TXCFG */
inline constexpr uint32_t kRegRxCfg = 0x44u;        /* RGE_RXCFG */
inline constexpr uint32_t kRegEeCmd = 0x50u;        /* RGE_EECMD */
inline constexpr uint32_t kRegCsiDr = 0x64u;        /* RGE_CSIDR */
inline constexpr uint32_t kRegCsiAr = 0x68u;        /* RGE_CSIAR */
inline constexpr uint32_t kRegPhyStat = 0x6Cu;      /* RGE_PHYSTAT */
inline constexpr uint32_t kRegTxStart = 0x90u;      /* RGE_TXSTART */
inline constexpr uint32_t kRegPhyOcp = 0xB8u;       /* RGE_PHYOCP */
inline constexpr uint32_t kRegRxMaxSize = 0xDAu;    /* RGE_RXMAXSIZE */
inline constexpr uint32_t kRegCPlusCmd = 0xE0u;     /* RGE_CPLUSCMD */
inline constexpr uint32_t kRegRxDescAddrLo = 0xE4u; /* RGE_RXDESC_ADDR_LO */
inline constexpr uint32_t kRegRxDescAddrHi = 0xE8u; /* RGE_RXDESC_ADDR_HI */
inline constexpr uint32_t kRegPpsw = 0xF2u;         /* RGE_PPSW */
inline constexpr uint32_t kRegAddr0 = 0x19E0u;      /* RGE_ADDR0 */
inline constexpr uint32_t kRegAddr1 = 0x19E4u;      /* RGE_ADDR1 */
inline constexpr uint32_t kRegRssCtrl = 0x4500u;    /* RGE_RSS_CTRL */

/* RGE_CSIAR (0x68, 32-bit) and PCIe DevCtl accessed via CSI. */
inline constexpr uint32_t kCsiArByteEn = 0x0000000Fu;
inline constexpr uint32_t kCsiArByteEnShift = 12u;
inline constexpr uint32_t kCsiArAddrMask = 0x00000FFFu;
inline constexpr uint32_t kCsiArBusy = 0x80000000u;
inline constexpr uint32_t kPciDevCtl = 0x78u;
inline constexpr uint32_t kPciDevCtlRelaxedOrder = 1u << 4;
inline constexpr uint32_t kPciDevCtlNoSnoop = 1u << 11;

/* RGE_CMD (0x37, 8-bit) */
inline constexpr uint8_t kCmdTxEnb = 0x04u;
inline constexpr uint8_t kCmdRxEnb = 0x08u;
inline constexpr uint8_t kCmdReset = 0x10u;

/* RGE_EECMD (0x50, 8-bit) */
inline constexpr uint8_t kEeCmdWriteCfg = 0xC0u;

/* RGE_TXSTART (0x90, 16-bit) */
inline constexpr uint16_t kTxStartStart = 0x0001u;

/* RGE_TXCFG (0x40, 32-bit) */
inline constexpr uint32_t kTxCfgConfig = 0x03000700u;
inline constexpr uint32_t kTxCfgHwRev = 0x7CF00000u;

/* RGE_RXCFG (0x44, 32-bit) */
inline constexpr uint32_t kRxCfgAllPhys = 0x00000001u;
inline constexpr uint32_t kRxCfgIndiv = 0x00000002u;
inline constexpr uint32_t kRxCfgMulti = 0x00000004u;
inline constexpr uint32_t kRxCfgBroad = 0x00000008u;
inline constexpr uint32_t kRxCfgEnbDescV1 = 0x01000000u;
inline constexpr uint32_t kRxCfgConfig8125b = 0x41000C00u;

/* RGE_CPLUSCMD (0xE0, 16-bit) & RGE_PPSW (0xF2, 8-bit) */
inline constexpr uint16_t kCPlusCmdRxCsum = 0x0020u;
inline constexpr uint8_t kPpswRxDvGate = 0x08u;

/* RGE_PHYOCP (0xB8, 32-bit) internal PHY indirect access (RGE_PHYBASE = 0x0A40). */
inline constexpr uint32_t kPhyOcpDataMask = 0x0000FFFFu;
inline constexpr uint32_t kPhyOcpBusy = 0x80000000u;
inline constexpr uint32_t kPhyOcpAddrShift = 16u;
inline constexpr uint16_t kOcpPhyBmcr = 0xA400u;     /* MII reg 0: BMCR */
inline constexpr uint16_t kOcpPhyBmsr = 0xA402u;     /* MII reg 1: BMSR */
inline constexpr uint16_t kOcpPhyId1 = 0xA404u;      /* MII reg 2: PHYIDR1 (0x001c) */
inline constexpr uint16_t kOcpPhyId2 = 0xA406u;      /* MII reg 3: PHYIDR2 */
inline constexpr uint16_t kOcpPhyAdv = 0xA408u;      /* MII reg 4: ANAR (10/100 + PAUSE) */
inline constexpr uint16_t kOcpPhyCtrl1000 = 0xA412u; /* MII reg 9: 100T2CR (1000BASE-T adv) */
inline constexpr uint16_t kOcpPhy2500Adv = 0xA5D4u;  /* AN 2.5GBASE-T control */

inline constexpr uint16_t kBmcrAnEnable = 0x1000u;
inline constexpr uint16_t kBmcrPowerDown = 0x0800u;
inline constexpr uint16_t kBmcrAnRestart = 0x0200u;
inline constexpr uint16_t kAdv10_100FullPause = 0x0DE1u;
inline constexpr uint16_t kAdv1000FullHalf = 0x0300u;
inline constexpr uint16_t kAdv2500Full = 0x0080u; /* RGE_ADV_2500TFDX */

/* RGE_PHYSTAT (0x6C, 16-bit) */
inline constexpr uint16_t kPhyStatFdx = 0x0001u;
inline constexpr uint16_t kPhyStatLink = 0x0002u;
inline constexpr uint16_t kPhyStat10Mbps = 0x0004u;
inline constexpr uint16_t kPhyStat100Mbps = 0x0008u;
inline constexpr uint16_t kPhyStat1000Mbps = 0x0010u;
inline constexpr uint16_t kPhyStat2500Mbps = 0x0400u;

/* Ring & TX linearize pool geometry:
 *   - RX/TX rings: 256 x 16 B = 4 KiB each (fits inside one 16 KiB ARM64 page).
 *   - TX linearize pool: 8 x 2 KiB = 16 KiB (exact capacity of one 16 KiB ARM64 page). */
inline constexpr uint32_t kRxRingSize = 256u;
inline constexpr uint32_t kTxRingSize = 256u;
inline constexpr uint32_t kRxBufSize = 2048u;
inline constexpr uint32_t kTxLinSlots = 8u;
inline constexpr uint32_t kTxLinSlotSize = 2048u;
inline constexpr uint8_t kTxLinNoSlot = 0xFFu;
inline constexpr uint32_t kTxMaxSegs = 16u;
inline constexpr uint32_t kRxPollBatchMax = 64u;
inline constexpr uint32_t kEthHdrLen = 14u;
inline constexpr uint32_t kEthFcsLen = 4u;
inline constexpr uint32_t kEthMaxFrameLen = 1522u; /* 1500 MTU + 14 HDR + 4 VLAN + 4 FCS */

/* Legacy 16-byte DMA descriptor matching OpenBSD struct rl_desc (sys/dev/ic/rtl81x9reg.h,
 * used when RGE_RXCFG_ENBDESCV1 is clear and RSS is off). */
struct alignas(16) RtlDesc {
    volatile uint32_t cmdsts;
    volatile uint32_t extsts;
    volatile uint32_t addr_lo;
    volatile uint32_t addr_hi;
};
static_assert(sizeof(RtlDesc) == 16u, "RTL8125 legacy DMA descriptor must be 16 bytes");
static_assert((kRxRingSize & (kRxRingSize - 1u)) == 0u, "RX ring size must be a power of two");
static_assert((kTxRingSize & (kTxRingSize - 1u)) == 0u, "TX ring size must be a power of two");
static_assert(kTxLinSlots * kTxLinSlotSize == 16384u, "TX linearize pool must fit in one 16 KiB page");

inline constexpr uint32_t kDescOwn = 0x80000000u;           /* RL_TDESC_CMD_OWN / RL_RDESC_CMD_OWN */
inline constexpr uint32_t kDescEor = 0x40000000u;           /* RL_TDESC_CMD_EOR / RL_RDESC_CMD_EOR */
inline constexpr uint32_t kDescSof = 0x20000000u;           /* RL_TDESC_CMD_SOF */
inline constexpr uint32_t kDescEof = 0x10000000u;           /* RL_TDESC_CMD_EOF */
inline constexpr uint32_t kRxDescErrSum = 1u << 21;         /* re.c: rxstat >>= 1 -> RL_RDESC_STAT_RXERRSUM */
inline constexpr uint32_t kRxDescFragLenMask = 0x00003FFFu; /* RGE_RDCMDSTS_FRAGLEN */
inline constexpr uint32_t kTxDescLenMask = 0x0000FFFFu;     /* RL_TDESC_CMD_FRAGLEN */

struct PhyLink {
    bool up;
    uint32_t speed_mbps;
    bool full_duplex;
    bool hw_fault;
};

struct RegistryLinkProps {
    uint64_t status;
    uint64_t speed_bps;
};

constexpr RegistryLinkProps registry_link_props(bool up, uint32_t speed_mbps) noexcept {
    if (!up) return {1ULL, 0ULL};
    return {3ULL, static_cast<uint64_t>(speed_mbps) * 1000000ULL};
}

constexpr uint64_t link_poll_interval_us(bool up) noexcept {
    return up ? 500000ULL : 200000ULL;
}

enum class SubmitBlock : uint8_t {
    Ready = 0u,
    ZeroSegs = 1u,
    RingFull = 2u,
    LinBusy = 3u,
};

struct TxBouncePool {
    static constexpr uint32_t kFullMask = (1u << kTxLinSlots) - 1u;
    uint32_t used_mask = 0u;

    constexpr uint8_t alloc() noexcept {
        for (uint8_t i = 0u; i < kTxLinSlots; ++i) {
            const uint32_t bit = 1u << i;
            if ((used_mask & bit) == 0u) {
                used_mask |= bit;
                return i;
            }
        }
        return kTxLinNoSlot;
    }

    constexpr void free(uint8_t slot) noexcept {
        if (slot < kTxLinSlots) used_mask &= ~(1u << slot);
    }

    constexpr bool has_free() const noexcept { return used_mask != kFullMask; }
};

constexpr uint32_t ring_used(uint32_t head, uint32_t tail, uint32_t ring_size = kTxRingSize) noexcept {
    return (head - tail) & (ring_size - 1u);
}

constexpr uint32_t ring_avail(uint32_t head, uint32_t tail, uint32_t ring_size = kTxRingSize) noexcept {
    return (ring_size - 1u) - ring_used(head, tail, ring_size);
}

constexpr SubmitBlock check_submit(uint32_t head, uint32_t tail, uint32_t need_descs, bool need_linear,
                                   const TxBouncePool &pool, uint32_t ring_size = kTxRingSize) noexcept {
    if (need_descs == 0u) return SubmitBlock::ZeroSegs;
    if (need_descs > ring_avail(head, tail, ring_size)) return SubmitBlock::RingFull;
    if (need_linear && !pool.has_free()) return SubmitBlock::LinBusy;
    return SubmitBlock::Ready;
}

/* Split [va, va + len) at page_size boundaries so every chunk maps to a single physical page. */
constexpr bool split_page_chunks(uintptr_t va, size_t len, size_t page_size, uintptr_t *out_va,
                                 uint32_t *out_len, uint32_t max_chunks, uint32_t &out_count) noexcept {
    out_count = 0u;
    if (len == 0u || page_size == 0u) return true;
    const size_t page_mask = page_size - 1u;
    uintptr_t cur = va;
    size_t rem = len;
    while (rem > 0u) {
        const size_t avail_in_page = page_size - (static_cast<size_t>(cur) & page_mask);
        const size_t chunk = (rem < avail_in_page) ? rem : avail_in_page;
        if (out_count >= max_chunks) return false;
        out_va[out_count] = cur;
        out_len[out_count] = static_cast<uint32_t>(chunk);
        out_count++;
        cur += chunk;
        rem -= chunk;
    }
    return true;
}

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

/* RGE_RXCFG_ENBDESCV1 (bit 24) selects 32-byte V1 RX descriptors (struct rge_rx_desc in
 * if_rgereg.h), so clear it for our 16-byte RX ring (parallel to rge_init() when V1 is unused). */
constexpr uint32_t build_rx_config(bool promisc) noexcept {
    uint32_t rxcfg = (kRxCfgConfig8125b & ~kRxCfgEnbDescV1) | kRxCfgBroad | kRxCfgMulti | kRxCfgIndiv;
    if (promisc) rxcfg |= kRxCfgAllPhys;
    return rxcfg;
}

constexpr PhyLink decode_phy_status(uint16_t raw) noexcept {
    if (raw == 0xFFFFu) return {false, 0u, false, true};
    if ((raw & kPhyStatLink) == 0u) return {false, 0u, false, false};
    if ((raw & kPhyStat2500Mbps) != 0u) return {true, 2500u, true, false};
    if ((raw & kPhyStat1000Mbps) != 0u) return {true, 1000u, true, false};
    if ((raw & kPhyStat100Mbps) != 0u) return {true, 100u, (raw & kPhyStatFdx) != 0u, false};
    if ((raw & kPhyStat10Mbps) != 0u) return {true, 10u, (raw & kPhyStatFdx) != 0u, false};
    return {true, 1000u, (raw & kPhyStatFdx) != 0u, false};
}

constexpr uint32_t encode_rx_desc_cmdsts(uint32_t buf_len, bool is_eor) noexcept {
    return kDescOwn | (is_eor ? kDescEor : 0u) | (buf_len & kRxDescFragLenMask);
}

/* Validate a completed RX descriptor and strip the 4-byte Ethernet FCS. */
constexpr bool decode_rx_desc(uint32_t cmdsts, uint32_t max_frame_len, uint32_t &out_frame_len) noexcept {
    if ((cmdsts & kDescOwn) != 0u) return false;
    if ((cmdsts & (kDescSof | kDescEof)) != (kDescSof | kDescEof)) return false;
    if ((cmdsts & kRxDescErrSum) != 0u) return false;
    const uint32_t raw_len = cmdsts & kRxDescFragLenMask;
    if (raw_len < kEthHdrLen + kEthFcsLen) return false;
    const uint32_t frame_len = raw_len - kEthFcsLen;
    if (frame_len > max_frame_len) return false;
    out_frame_len = frame_len;
    return true;
}

constexpr uint32_t encode_tx_desc_cmdsts(uint32_t seg_len, bool is_sof, bool is_eof, bool is_eor) noexcept {
    uint32_t cmdsts = kDescOwn | (seg_len & kTxDescLenMask);
    if (is_sof) cmdsts |= kDescSof;
    if (is_eof) cmdsts |= kDescEof;
    if (is_eor) cmdsts |= kDescEor;
    return cmdsts;
}

constexpr bool is_valid_ocp_reg(uint16_t reg) noexcept {
    return reg != 0u && (reg & 0x1u) == 0u;
}

constexpr uint32_t encode_phy_ocp_read(uint16_t reg) noexcept {
    return static_cast<uint32_t>(reg >> 1) << kPhyOcpAddrShift;
}

constexpr uint32_t encode_phy_ocp_write(uint16_t reg, uint16_t val) noexcept {
    return kPhyOcpBusy | (static_cast<uint32_t>(reg >> 1) << kPhyOcpAddrShift) | static_cast<uint32_t>(val);
}

using rk3588_eth::is_valid_unicast_mac;

/* Deterministic IEEE 802 locally-administered unicast fallback for blank RTL8125B eFuse. */
constexpr void fill_fallback_mac(uint8_t out_mac[6]) noexcept {
    out_mac[0] = 0x02u;
    out_mac[1] = 0x52u;
    out_mac[2] = 0x4Bu;
    out_mac[3] = 0x35u;
    out_mac[4] = 0x88u;
    out_mac[5] = 0x01u;
}

} // namespace malum::rk3588_rtl8125
