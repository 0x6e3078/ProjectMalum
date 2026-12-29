/* SPDX-License-Identifier: MIT */
#pragma once
/* RK3588 GMAC1: registers, descriptors and pure decoding. No KPI calls, so host tests can use it.
 *
 * Page numbers are those of Rockchip's RK3588 TRM Part 1 V1.0 (2022-03-09), the only source for the controller. The PHY is
 * from Motorcomm's YT8531 datasheet v1.00 and IEEE 802.3, the delays from measurements: docs/clean-room/rk3588-gmac.md. */

#include <stdint.h>

#include "firmware_fdt.hpp"
#include "rk3588_eth_mac.hpp"

namespace malum::rk3588_gmac {

/* Rockchip registers whose upper half says which bits of the lower half to write. */
constexpr uint32_t masked(uint32_t mask, uint32_t value) noexcept {
    return (mask << 16) | value;
}

struct Link {
    bool up = false;
    uint32_t speed_mbps = 0u;
    bool full_duplex = false;
    constexpr bool operator==(const Link &) const = default;
};

/* YT8531 datasheet, tables 32, 33 and 45. The status register is the PHY's own, so other PHYs need another decoder. */
inline constexpr uint32_t kYt8531Id = 0x4F51E91Bu;
inline constexpr uint32_t kYt8531Status = 0x11u;
inline constexpr uint32_t kYtLinkNow = 1u << 10, kYtResolved = 1u << 11, kYtFullDuplex = 1u << 13;

/* The mode in use. No link while it isn't resolved or has the reserved speed. */
constexpr Link decode_link(uint32_t status) noexcept {
    constexpr uint32_t kSpeeds[4] = {10u, 100u, 1000u, 0u};
    const uint32_t speed = kSpeeds[(status >> 14) & 3u];
    if ((status & kYtLinkNow) == 0u || (status & kYtResolved) == 0u || speed == 0u) return {};
    return {true, speed, (status & kYtFullDuplex) != 0u};
}

/* The transmit delay in elements of the SoC's delay line. It has 200 (TRM 25.6.11), but on an Orange Pi 5 at 1000 Mbit/s
 * 112 is the most that was seen to work: 120 loses nearly every frame, 128 all, and the link stays up. */
inline constexpr uint32_t kMaxTxDelay = 112u;

/* Takes the device tree's tx_delay, one big-endian cell. False if it is missing or outside 0..kMaxTxDelay. */
constexpr bool choose_tx_delay(const uint8_t *property, uint32_t property_size, uint32_t &delay) noexcept {
    delay = 0u;
    if (!property || property_size != 4u) return false;
    const uint32_t value = firmware::load_be32(property);
    if (value > kMaxTxDelay) return false;
    delay = value;
    return true;
}

/* Where the address came from, for the log. kNone means the driver refuses to enable Ethernet. */
enum class MacSource : uint8_t { kNone, kFirmware, kSerial };

/* Prefer the board's /ethernet@fe1c0000 mac-address property; otherwise derive a locally administered unicast
 * address from the root serial-number. Without either, return kNone instead of inventing a shared address. */
constexpr MacSource choose_mac(const uint8_t *property, uint32_t property_size, const uint8_t *serial,
                               uint32_t serial_size, uint8_t out[6]) noexcept {
    if (property_size == 6u && rk3588_eth::is_valid_unicast_mac(property)) {
        for (uint32_t i = 0u; i < 6u; ++i)
            out[i] = property[i];
        return MacSource::kFirmware;
    }
    uint64_t hash = 0xCBF29CE484222325ULL; /* FNV-1a */
    uint32_t used = 0u;
    bool nonzero = false;
    for (; serial && used < serial_size && serial[used] != 0u; ++used) {
        hash = (hash ^ serial[used]) * 0x100000001B3ULL;
        nonzero = nonzero || serial[used] != '0';
    }
    if (used < 8u || !nonzero) {
        for (uint32_t i = 0u; i < 6u; ++i)
            out[i] = 0u;
        return MacSource::kNone;
    }
    out[0] = 0x02u; /* locally administered, unicast */
    for (uint32_t i = 1u; i < 6u; ++i)
        out[i] = static_cast<uint8_t>(hash >> (8u * i));
    return MacSource::kSerial;
}

/* GMAC1 MMIO region (TRM Part 1 Table 1-1 p.17) and frame/ring geometry. */
inline constexpr uint32_t kMacPhys = 0xFE1C0000u;
inline constexpr uint32_t kMacSize = 0x10000u;
inline constexpr uint32_t kRing = 256u;
inline constexpr uint32_t kBuffer = 2048u;
inline constexpr uint32_t kHeader = 14u;
inline constexpr uint32_t kMaxFrame = 1518u;
inline constexpr uint32_t kFcsBytes = 4u;

/* Normal TX/RX descriptor (16 bytes; TRM 25.6.3, 25.6.4, 25.6.8, 25.6.9). */
struct alignas(16) Desc {
    uint32_t d0 = 0u;
    uint32_t d1 = 0u;
    uint32_t d2 = 0u;
    uint32_t d3 = 0u;
};
static_assert(sizeof(Desc) == 16u);

inline constexpr uint32_t kTxRingOffset = 0u;
inline constexpr uint32_t kRxRingOffset = kRing * sizeof(Desc);
inline constexpr uint32_t kTxBufOffset = 2u * kRing * sizeof(Desc);
inline constexpr uint32_t kRxBufOffset = kTxBufOffset + kRing * kBuffer;
inline constexpr uint32_t kArenaBytes = kRxBufOffset + kRing * kBuffer;

/* GMAC MAC registers (TRM 25.4.1-25.4.2). */
inline constexpr uint32_t kMacConfig = 0x0000u;       /* p.1602 */
inline constexpr uint32_t kMacPacketFilter = 0x0008u; /* p.1610 */
inline constexpr uint32_t kMacQ0TxFlowCtrl = 0x0070u; /* p.1623 */
inline constexpr uint32_t kMacRxFlowCtrl = 0x0090u;   /* p.1625 */
inline constexpr uint32_t kMacRxQCtrl0 = 0x00A0u;     /* p.1627 */
inline constexpr uint32_t kMacIntrEnable = 0x00B4u;   /* p.1635 */
inline constexpr uint32_t kVersion = 0x0110u;         /* GMAC_MAC_Version, p.1651 */
inline constexpr uint32_t kHwFeature0 = 0x011Cu;      /* GMAC_MAC_HW_Feature0, p.1652 */
inline constexpr uint32_t kHwFeature1 = 0x0120u;      /* GMAC_MAC_HW_Feature1, p.1655 */
inline constexpr uint32_t kMacMdioAddr = 0x0200u;     /* p.1662 */
inline constexpr uint32_t kMacMdioData = 0x0204u;     /* p.1665 */
inline constexpr uint32_t kMacAddr0High = 0x0300u;    /* p.1668 */
inline constexpr uint32_t kMacAddr0Low = 0x0304u;     /* p.1669 */
inline constexpr uint32_t kMmcControl = 0x0700u;      /* p.1669 */

/* GMAC_MAC_Configuration bits (pp.1605-1608). */
inline constexpr uint32_t kMacRe = 1u << 0;
inline constexpr uint32_t kMacTe = 1u << 1;
inline constexpr uint32_t kMacDo = 1u << 10;
inline constexpr uint32_t kMacDm = 1u << 13;
inline constexpr uint32_t kMacFes = 1u << 14;
inline constexpr uint32_t kMacPs = 1u << 15;

/* GMAC_MAC_Packet_Filter bits (pp.1610-1613). */
inline constexpr uint32_t kFilterPr = 1u << 0;
inline constexpr uint32_t kFilterPm = 1u << 4;
inline constexpr uint32_t kFilterRa = 1u << 31;

/* GMAC_MAC_RxQ_Ctrl0 (pp.1627-1628). */
inline constexpr uint32_t kRxQ0EnDcbGen = 2u << 0;

/* GMAC_MAC_MDIO_Address bits (pp.1662-1665). */
inline constexpr uint32_t kMdioGb = 1u << 0;
inline constexpr uint32_t kMdioGocWrite = 1u << 2;
inline constexpr uint32_t kMdioGocRead = 3u << 2;
inline constexpr uint32_t kMdioCr150To250 = 4u << 8; /* pclk_php_root = 150 MHz -> MDC = CSR/102 */
inline constexpr uint32_t kMdioRdaShift = 16u;
inline constexpr uint32_t kMdioPaShift = 21u;

/* GMAC_MAC_Address0_High (p.1668) and GMAC_MMC_Control (p.1670). */
inline constexpr uint32_t kMacAddr0Ae = 1u << 31;
inline constexpr uint32_t kMmcCntFreez = 1u << 3;

/* GMAC MTL registers (pp.1713-1737). */
inline constexpr uint32_t kMtlOpMode = 0x0C00u;     /* p.1713 */
inline constexpr uint32_t kMtlRxQDmaMap0 = 0x0C30u; /* p.1719 */
inline constexpr uint32_t kMtlTxQ0OpMode = 0x0D00u; /* p.1730 */
inline constexpr uint32_t kMtlRxQ0OpMode = 0x0D30u; /* p.1735 */

inline constexpr uint32_t kMtlTxTsf = 1u << 1;
inline constexpr uint32_t kMtlTxQEn = 2u << 2;
inline constexpr uint32_t kMtlTxTqsShift = 16u;
inline constexpr uint32_t kMtlRxRsf = 1u << 5;
inline constexpr uint32_t kMtlRxRqsShift = 20u;

/* GMAC DMA registers (pp.1740-1761). */
inline constexpr uint32_t kDmaMode = 0x1000u;          /* p.1740 */
inline constexpr uint32_t kDmaSysBusMode = 0x1004u;    /* p.1742 */
inline constexpr uint32_t kDmaCh0Control = 0x1100u;    /* p.1747 */
inline constexpr uint32_t kDmaCh0TxControl = 0x1104u;  /* p.1747 */
inline constexpr uint32_t kDmaCh0RxControl = 0x1108u;  /* p.1749 */
inline constexpr uint32_t kDmaCh0TxListAddr = 0x1114u; /* p.1751 */
inline constexpr uint32_t kDmaCh0RxListAddr = 0x111Cu; /* p.1751 */
inline constexpr uint32_t kDmaCh0TxTailPtr = 0x1120u;  /* p.1752 */
inline constexpr uint32_t kDmaCh0RxTailPtr = 0x1128u;  /* p.1752 */
inline constexpr uint32_t kDmaCh0TxRingLen = 0x112Cu;  /* p.1752 */
inline constexpr uint32_t kDmaCh0RxRingLen = 0x1130u;  /* p.1753 */
inline constexpr uint32_t kDmaCh0IntrEnable = 0x1134u; /* p.1753 */
inline constexpr uint32_t kDmaCh0Status = 0x1160u;     /* p.1757 */

inline constexpr uint32_t kDmaModeSwr = 1u << 0;
inline constexpr uint32_t kDmaSysBusFb = 1u << 0;
inline constexpr uint32_t kDmaSysBusBlen4 = 1u << 1;
inline constexpr uint32_t kDmaSysBusBlen8 = 1u << 2;
inline constexpr uint32_t kDmaSysBusBlen16 = 1u << 3;
inline constexpr uint32_t kDmaSysBusAal = 1u << 12;
inline constexpr uint32_t kDmaSysBusRdOsr1 = 1u << 16; /* reset value: 2 outstanding reads */

inline constexpr uint32_t kDmaTxSt = 1u << 0;
inline constexpr uint32_t kDmaTxOsf = 1u << 4;
inline constexpr uint32_t kDmaPblShift = 16u;
inline constexpr uint32_t kDmaRxSr = 1u << 0;
inline constexpr uint32_t kDmaRxRbszShift = 1u; /* RBSZ[13:0] sits in bits [14:1]; [3:1] RO 0 */

inline constexpr uint32_t kDmaStatFbe = 1u << 12;
inline constexpr uint32_t kDmaStatAis = 1u << 14;
inline constexpr uint32_t kDmaStatW1cMask = 0xFFC7u; /* bits 15..6 and 2..0; reserved 5:3 kept 0 */

/* Descriptor bits (TRM 25.6.3-25.6.4 pp.1801-1806, 25.6.8-25.6.9 pp.1814-1820). */
inline constexpr uint32_t kTdes2B1lMask = 0x3FFFu;
inline constexpr uint32_t kTdes3FlMask = 0x7FFFu;
inline constexpr uint32_t kTdes3Es = 1u << 15;
inline constexpr uint32_t kTdes3De = 1u << 23;
inline constexpr uint32_t kTdes3Ld = 1u << 28;
inline constexpr uint32_t kTdes3Fd = 1u << 29;
inline constexpr uint32_t kTdes3Own = 1u << 31;

inline constexpr uint32_t kRdes2Daf = 1u << 17;
inline constexpr uint32_t kRdes3PlMask = 0x7FFFu;
inline constexpr uint32_t kRdes3Es = 1u << 15;
inline constexpr uint32_t kRdes3Buf1v = 1u << 24;
inline constexpr uint32_t kRdes3Rs2v = 1u << 27;
inline constexpr uint32_t kRdes3Ld = 1u << 28;
inline constexpr uint32_t kRdes3Fd = 1u << 29;
inline constexpr uint32_t kRdes3Ctxt = 1u << 30;
inline constexpr uint32_t kRdes3Own = 1u << 31;

/* IEEE 802.3 Clause 22/40 standard PHY registers (not in RK3588 TRM). */
inline constexpr uint8_t kPhyAddr = 1u; /* Orange Pi 5 board fact */
inline constexpr uint8_t kPhyBmcr = 0x00u;
inline constexpr uint8_t kPhyId1 = 0x02u;
inline constexpr uint8_t kPhyId2 = 0x03u;
inline constexpr uint8_t kPhyAnar = 0x04u;
inline constexpr uint8_t kPhyGbcr = 0x09u;
inline constexpr uint16_t kBmcrAnRestart = 1u << 9;
inline constexpr uint16_t kBmcrAnEnable = 1u << 12;
inline constexpr uint16_t kAnar10_100NoPause = 0x01E1u; /* 10/100 HD+FD, selector 1, pause bits 0 */
inline constexpr uint16_t kGbcr1000Mask = 0x0300u;
inline constexpr uint16_t kGbcr1000Full = 0x0200u;

/* CRU CPLL registers used for pure clock-rate decoding (TRM pp.54-56, 60-61, 359-360). */
inline constexpr uint32_t kCruOscHz = 24'000'000u;
inline constexpr uint32_t kGmacRgmiiHz = 125'000'000u;
inline constexpr uint32_t kCpllBp = 1u << 15;
inline constexpr uint32_t kCpllLock = 1u << 15;
inline constexpr uint32_t kModeCpllShift = 8u;
inline constexpr uint32_t kModeCpllNormal = 1u;

/* Decode CPLL frequency in Hz from CON0, CON1, CON2, CON6, MODE_CON00. Returns 0 if invalid/unlocked. */
constexpr uint64_t decode_cpll_hz(uint32_t con0, uint32_t con1, uint32_t con2, uint32_t con6,
                                  uint32_t mode_con00) noexcept {
    if (((mode_con00 >> kModeCpllShift) & 3u) != kModeCpllNormal) return 0u;
    if ((con6 & kCpllLock) == 0u || (con0 & kCpllBp) != 0u) return 0u;
    const uint32_t m = con0 & 0x3FFu;
    const uint32_t s = (con1 >> 6) & 7u;
    const uint32_t p = con1 & 0x3Fu;
    if (m < 64u || p == 0u || s > 6u) return 0u;
    const int64_t k = static_cast<int16_t>(con2 & 0xFFFFu);
    const int64_t scaled = static_cast<int64_t>(m) * 65536LL + k;
    if (scaled <= 0) return 0u;
    const int64_t denom = static_cast<int64_t>(p) * (65536LL << s);
    return static_cast<uint64_t>((scaled * static_cast<int64_t>(kCruOscHz)) / denom);
}

/* Choose CRU_CLKSEL_CON83 div_con (0..127 -> divide by 1..128) for 125 MHz within 50 ppm. */
constexpr bool choose_gmac_125m_div(uint64_t cpll_hz, uint32_t &div_con) noexcept {
    div_con = 0u;
    if (cpll_hz < kGmacRgmiiHz) return false;
    const uint64_t div = (cpll_hz + kGmacRgmiiHz / 2u) / kGmacRgmiiHz;
    if (div == 0u || div > 128u) return false;
    const uint64_t actual = cpll_hz / div;
    const uint64_t err = actual >= kGmacRgmiiHz ? actual - kGmacRgmiiHz : kGmacRgmiiHz - actual;
    if (err * 20'000u > kGmacRgmiiHz) return false; /* > 50 ppm */
    div_con = static_cast<uint32_t>(div - 1u);
    return true;
}

/* Encode MAC_Configuration speed and duplex bits for a resolved link (TRM pp.1605-1606). */
constexpr uint32_t encode_mac_config(const Link &link) noexcept {
    uint32_t cfg = link.full_duplex ? kMacDm : kMacDo; /* half duplex suppresses self-reception */
    if (link.speed_mbps == 100u)
        cfg |= kMacPs | kMacFes;
    else if (link.speed_mbps == 10u)
        cfg |= kMacPs;
    return cfg;
}

/* Decode MTL TX/RX queue size encodings (256-byte blocks minus 1) from GMAC_MAC_HW_Feature1 (pp.1657-1658). */
constexpr uint32_t decode_mtl_tqs(uint32_t hw_feature1) noexcept {
    const uint32_t code = (hw_feature1 >> 6) & 0x1Fu;
    if (code >= 1u && code <= 10u) return ((1u << (code - 1u)) - 1u) & 0x3Fu;
    return 0x3Fu; /* TRM p.1657 reset value: 16 KB = 64 blocks */
}

constexpr uint32_t decode_mtl_rqs(uint32_t hw_feature1) noexcept {
    const uint32_t code = hw_feature1 & 0x1Fu;
    if (code >= 1u && code <= 11u) return ((1u << (code - 1u)) - 1u) & 0x7Fu;
    return 0x7Fu; /* TRM p.1658 reset value: 32 KB = 128 blocks */
}

enum class Rx : uint8_t { kNone, kBad, kFrame };

/* Decode a write-back RX normal descriptor (TRM pp.1817-1820). Length excludes the 4-byte FCS. */
constexpr Rx decode_rx(uint32_t d2, uint32_t d3, bool promiscuous, uint32_t &length) noexcept {
    length = 0u;
    if ((d3 & kRdes3Own) != 0u) return Rx::kNone;
    if ((d3 & kRdes3Ctxt) != 0u) return Rx::kBad;
    if ((d3 & (kRdes3Fd | kRdes3Ld)) != (kRdes3Fd | kRdes3Ld)) return Rx::kBad;
    if ((d3 & kRdes3Es) != 0u) return Rx::kBad;
    if (!promiscuous && (d3 & kRdes3Rs2v) != 0u && (d2 & kRdes2Daf) != 0u) return Rx::kBad;
    const uint32_t raw = d3 & kRdes3PlMask;
    if (raw < kHeader + kFcsBytes || raw > kMaxFrame + kFcsBytes) return Rx::kBad;
    length = raw - kFcsBytes;
    return Rx::kFrame;
}

/* True if a write-back TX normal descriptor reports a transmit error (TRM pp.1805-1806). */
constexpr bool tx_desc_error(uint32_t d3) noexcept {
    return (d3 & (kTdes3Es | kTdes3De)) != 0u;
}

} // namespace malum::rk3588_gmac
