#pragma once
/* Synopsys DWC_usb3 global-register settings the Pi 5 device tree asks for on both RP1 xHCIs
 * (rp1.dtsi + bcm2712-rpi-5-b.dts, usb@200000 and usb@300000). Pure so tests/dwc3_quirks_driver.cpp
 * can check the arithmetic on the host. Register offsets and bit positions are Synopsys hardware
 * facts (DWC_usb3 register map); RP1 reports GSNPSID 0x5533330b, i.e. DWC_usb3 3.30b.
 *
 *   GSBUSCFG1 (0xc104) bits 11:8  PIPETRANSLIMIT: outstanding AXI pipelined transfers minus one.
 *                                 The DT asks for a limit of 8, so the field gets 7.
 *   GTXTHRCFG (0xc108)            DWC_usb3 layout: MAXTXBURSTSIZE bits 23:16, TXPKTCNT bits 27:24,
 *                                 PKTCNTSEL bit 29. DWC_usb31/32 use a different layout, so these
 *                                 are only applied when GSNPSID says DWC_usb3.
 *   GUCTL1    (0xc11c)            PARKMODE_DISABLE_FSLS bit 15, _HS bit 16, _SS bit 17,
 *                                 NAK_PER_ENH_FS bit 19. Present from DWC_usb3 2.50a.
 *   GUSB3PIPECTL(0) (0xc2c0)      DISRXDETINP3 bit 28.
 *
 * Why, in short: park mode stalls bulk endpoints when several streams are active; enhanced FS NAK
 * handling stops full-speed devices that NAK a lot from eating bus time; TX thresholding with a
 * burst of 8 and a 2-packet threshold avoids SuperSpeed OUT underruns over the slower AXI-to-PCIe
 * path; and with DISRXDETINP3 the PHY stops doing receiver detection while in P3, which on this
 * PHY causes SuperSpeed devices to drop off. */

#include <stdint.h>

namespace ravyn::dwc3 {

inline constexpr uint32_t kGsbuscfg1 = 0xC104u;
inline constexpr uint32_t kGtxthrcfg = 0xC108u;
inline constexpr uint32_t kGuctl1 = 0xC11Cu;
inline constexpr uint32_t kGusb3pipectl0 = 0xC2C0u;

inline constexpr uint32_t kIpDwc3 = 0x5533u;

inline constexpr uint32_t kPipeTransLimitShift = 8u;
inline constexpr uint32_t kPipeTransLimitMask = 0xFu << kPipeTransLimitShift;
inline constexpr uint32_t kAxiPipeLimit = 8u;    /* DT snps,axi-pipe-limit */
inline constexpr uint32_t kLegacyPipeField = 8u; /* what Malum wrote before (limit 9) */

inline constexpr uint32_t kTxThrPktCntSel = 1u << 29;
inline constexpr uint32_t kTxThrPktCntShift = 24u;
inline constexpr uint32_t kTxThrPktCntMask = 0xFu << kTxThrPktCntShift;
inline constexpr uint32_t kTxThrMaxBurstShift = 16u;
inline constexpr uint32_t kTxThrMaxBurstMask = 0xFFu << kTxThrMaxBurstShift;
inline constexpr uint32_t kTxThrNumPkt = 2u; /* DT snps,tx-thr-num-pkt */
inline constexpr uint32_t kTxMaxBurst = 8u;  /* DT snps,tx-max-burst */

inline constexpr uint32_t kGuctl1ParkFsls = 1u << 15;
inline constexpr uint32_t kGuctl1ParkHs = 1u << 16;
inline constexpr uint32_t kGuctl1ParkSs = 1u << 17;
inline constexpr uint32_t kGuctl1NakPerEnhFs = 1u << 19;
inline constexpr uint32_t kGuctl1Quirks =
    kGuctl1ParkFsls | kGuctl1ParkHs | kGuctl1ParkSs | kGuctl1NakPerEnhFs;

inline constexpr uint32_t kPipeDisRxDetInP3 = 1u << 28;

inline constexpr bool is_dwc_usb3(uint32_t gsnpsid) noexcept {
    return (gsnpsid >> 16) == kIpDwc3;
}

/* GUCTL1 exists from DWC_usb3 2.50a (revision field 0x250a). */
inline constexpr bool has_guctl1(uint32_t gsnpsid) noexcept {
    return is_dwc_usb3(gsnpsid) && (gsnpsid & 0xFFFFu) >= 0x250Au;
}

inline constexpr uint32_t gsbuscfg1_with_pipe_limit(uint32_t reg, uint32_t limit) noexcept {
    const uint32_t field = (limit == 0u ? 1u : (limit > 16u ? 16u : limit)) - 1u;
    return (reg & ~kPipeTransLimitMask) | (field << kPipeTransLimitShift);
}

inline constexpr uint32_t gtxthrcfg_host(uint32_t reg) noexcept {
    return (reg & ~(kTxThrPktCntMask | kTxThrMaxBurstMask)) | kTxThrPktCntSel |
           (kTxThrNumPkt << kTxThrPktCntShift) | (kTxMaxBurst << kTxThrMaxBurstShift);
}

inline constexpr uint32_t guctl1_with_quirks(uint32_t reg) noexcept {
    return reg | kGuctl1Quirks;
}

inline constexpr uint32_t pipectl_with_quirks(uint32_t reg) noexcept {
    return reg | kPipeDisRxDetInP3;
}

} // namespace ravyn::dwc3
