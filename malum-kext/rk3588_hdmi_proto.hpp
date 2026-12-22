#pragma once
/* Pure Radxa ROCK 5B (RK3588) VOP2 + DW-HDMI-QP0 + Samsung HDPTXPHY0 display protocol helpers.
 * Shared by rk3588_hdptx_phy.cpp, rk3588_hdmi_vop2.cpp, and C++20 host unit tests.
 *
 * Register maps and timing encodings verified against upstream Linux v6.14:
 *   - drivers/pmdomain/rockchip/pm-domains.c (RK3588_PD_VOP, RK3588_PD_VO1)
 *   - drivers/clk/rockchip/clk-rk3588.c & rst-rk3588.c
 *   - drivers/phy/rockchip/phy-rockchip-samsung-hdptx.c (148.5 MHz TMDS ROPLL)
 *   - drivers/gpu/drm/bridge/synopsys/dw-hdmi-qp.c & drivers/gpu/drm/rockchip/dw_hdmi_qp-rockchip.c
 *   - drivers/gpu/drm/rockchip/rockchip_drm_vop2.c & rockchip_vop2_reg.c
 * and ROCK 5B DTB (u-boot-inindev-v2025.10-rock5b.bin).
 */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::rk3588_hdmi {

/* Verified RK3588 physical MMIO bases (ROCK 5B DTB). */
inline constexpr uint64_t kSysGrfPhys = 0xFD58C000ULL;
inline constexpr uint64_t kVopGrfPhys = 0xFD5A4000ULL;
inline constexpr uint64_t kVo1GrfPhys = 0xFD5A8000ULL;
inline constexpr uint64_t kHdptx0GrfPhys = 0xFD5E0000ULL;
inline constexpr uint64_t kCruPhys = 0xFD7C0000ULL;
inline constexpr uint64_t kPmuCruPhys = kCruPhys + 0x30000ULL;
inline constexpr uint64_t kPmuPhys = 0xFD8D8000ULL;
inline constexpr uint64_t kVop2Phys = 0xFDD90000ULL;
inline constexpr uint64_t kHdmi0Phys = 0xFDE80000ULL;
inline constexpr uint64_t kHdptx0PhyPhys = 0xFED60000ULL;

/* Low-DRAM 32-bit framebuffer aperture (--mem-gb 12: sits above USB 32-bit pool 0x50000000..0x54000000).
 * VOP2 Esmart0 YRGB_MST is a 32-bit physical address when VOP IOMMU is bypassed. */
inline constexpr uint64_t kFbLowDramBase = 0x54000000ULL;
inline constexpr uint32_t kFbLowDramSize = 0x01000000u; /* 16 MiB (2 x 8 MiB 1080p32 buffers) */

/* Rockchip HIWORD_UPDATE encoding: upper 16 bits are write-enable mask, lower 16 bits are value. */
constexpr uint32_t hiword_update(uint16_t val, uint16_t mask) noexcept {
    return (static_cast<uint32_t>(mask) << 16) | static_cast<uint32_t>(val & mask);
}

/* RK3588 CRU register offsets (drivers/clk/rockchip/clk.h). */
constexpr uint32_t cru_clksel(uint32_t n) noexcept { return 0x0300u + n * 4u; }
constexpr uint32_t cru_clkgate(uint32_t n) noexcept { return 0x0800u + n * 4u; }
constexpr uint32_t cru_softrst(uint32_t n) noexcept { return 0x0A00u + n * 4u; }

/* RK3588 PMU registers (drivers/pmdomain/rockchip/pm-domains.c). */
inline constexpr uint32_t kPmuReqOff = 0x10Cu;
inline constexpr uint32_t kPmuAckOff = 0x118u;
inline constexpr uint32_t kPmuIdleOff = 0x120u;
inline constexpr uint32_t kPmuPwrOff = 0x14Cu;
inline constexpr uint32_t kPmuMemPwrOff = 0x1A0u;
inline constexpr uint32_t kPmuChainStOff = 0x1F0u;
inline constexpr uint32_t kPmuMemStOff = 0x1F8u;
inline constexpr uint32_t kPmuRepairStOff = 0x290u;

struct PmuDomainSpec {
    uint32_t pwr_reg_off;
    uint16_t pwr_mask;
    uint32_t mem_st_mask;
    uint32_t repair_st_mask;
    uint32_t req_reg_off;
    uint16_t req_mask;
    uint32_t idle_mask;
};

/* RK3588_PD_VOP (24) and RK3588_PD_VO1 (26) from rk3588_pm_domains[]. */
inline constexpr PmuDomainSpec kPdVop{
    0x4u, 1u << 1, 1u << 25, 1u << 16, 0x0u, (1u << 13) | (1u << 14), (1u << 13) | (1u << 14),
};
inline constexpr PmuDomainSpec kPdVo1{
    0x4u, 1u << 3, 1u << 27, 1u << 18, 0x4u, 1u << 0, 1u << 16,
};

/* SYS_GRF (0xfd58c000), VOP_GRF (0xfd5a4000), VO1_GRF (0xfd5a8000), HDPTX0_GRF (0xfd5e0000). */
inline constexpr uint32_t kSysGrfSocCon2 = 0x0308u;
inline constexpr uint32_t kSysGrfSocCon7 = 0x031Cu;
inline constexpr uint32_t kSysGrfSocStatus1 = 0x0384u;
inline constexpr uint16_t kHdmi0HpdIntClr = 1u << 12;
inline constexpr uint16_t kHdmi0HpdIntMsk = 1u << 13;
inline constexpr uint16_t kSetHpdPathMask = 3u << 12;
inline constexpr uint32_t kHdmi0LevelInt = 1u << 16;

inline constexpr uint32_t kVopGrfCon2 = 0x0008u;

inline constexpr uint32_t kVo1GrfCon0 = 0x0000u;
inline constexpr uint32_t kVo1GrfCon3 = 0x000Cu;
inline constexpr uint32_t kVo1GrfCon9 = 0x0024u;
inline constexpr uint16_t kVo1Con3Hdmi0Init = (1u << 9) | (1u << 10) | (1u << 11) | (1u << 13);
inline constexpr uint16_t kVo1Con9Hdmi0Grant = 1u << 10;

inline constexpr uint32_t kHdptxGrfCon0 = 0x0000u;
inline constexpr uint32_t kHdptxGrfStatus = 0x0080u;
inline constexpr uint16_t kHdptxIPllEn = 1u << 7;
inline constexpr uint16_t kHdptxIBiasEn = 1u << 6;
inline constexpr uint16_t kHdptxIBgrEn = 1u << 5;
inline constexpr uint32_t kHdptxOPllLockDone = 1u << 3;
inline constexpr uint32_t kHdptxOPhyClkRdy = 1u << 2;
inline constexpr uint32_t kHdptxOPhyRdy = 1u << 1;

/* DW-HDMI-QP (0xfde80000) registers (drivers/gpu/drm/bridge/synopsys/dw-hdmi-qp.h). */
inline constexpr uint32_t kHdmiCoreId = 0x0000u;
inline constexpr uint32_t kHdmiGlobalSwdisable = 0x0044u;
inline constexpr uint32_t kHdmiResetMgrStatus0 = 0x0050u;
inline constexpr uint32_t kHdmiResetMgrStatus1 = 0x0054u;
inline constexpr uint32_t kHdmiResetMgrStatus2 = 0x0058u;
inline constexpr uint32_t kHdmiTimerBaseConfig0 = 0x0080u;
inline constexpr uint32_t kHdmiCmuStatus = 0x00B0u;
inline constexpr uint32_t kHdmiCmuIpiClkFreq = 0x00B4u;
inline constexpr uint32_t kHdmiCmuVidqpClkFreq = 0x00B8u;
inline constexpr uint32_t kHdmiCmuLinkqpClkFreq = 0x00BCu;
inline constexpr uint32_t kHdmiI2cmFmSclConfig0 = 0x00E4u;
inline constexpr uint32_t kHdmiI2cmControl0 = 0x00ECu;
inline constexpr uint32_t kHdmiI2cmInterfaceCtrl0 = 0x00F4u;
inline constexpr uint32_t kHdmiHdcp2LogicConfig0 = 0x08E0u;
inline constexpr uint32_t kHdmiLinkConfig0 = 0x0968u;
inline constexpr uint32_t kHdmiPktschedPktConfig1 = 0x0A9Cu;
inline constexpr uint32_t kHdmiPktschedPktEn = 0x0AA8u;
inline constexpr uint32_t kHdmiPktAviContents0 = 0x0BE0u;
inline constexpr uint32_t kHdmiMainunit0IntMaskN = 0x3014u;
inline constexpr uint32_t kHdmiMainunit1IntMaskN = 0x3024u;
inline constexpr uint32_t kHdmiMainunit1IntClear = 0x3028u;
inline constexpr uint32_t kHdmiAvpVideoSwdisable = 1u << 6;
inline constexpr uint32_t kHdmiCmuDisplayClkMonitor = 0x3Fu;
inline constexpr uint32_t kHdmiCmuDisplayClkLocked = 0x15u; /* IPI+VIDQP+LINKQP locked & not off */
inline constexpr uint32_t kHdmiHdcp2Bypass = 1u << 0;
inline constexpr uint32_t kHdmiOpmodeDvi = 1u << 4;
inline constexpr uint32_t kHdmiPktschedAviFieldrate = 1u << 12;
inline constexpr uint32_t kHdmiPktschedAviTxEn = 1u << 13;
inline constexpr uint32_t kHdmiPktschedGcpTxEn = 1u << 3;

/* AVPUNIT registers (0x0800..0x0FFF) return SLVERR unless IPI/VIDQP/LINKQP clocks are locked. */
constexpr bool dw_hdmi_qp_avp_clocks_ready(uint32_t cmu_status) noexcept {
    return (cmu_status & kHdmiCmuDisplayClkMonitor) == kHdmiCmuDisplayClkLocked;
}

/* VOP2 (0xfdd90000) registers (drivers/gpu/drm/rockchip/rockchip_drm_vop2.h). */
inline constexpr uint32_t kVopRegCfgDone = 0x0000u;
inline constexpr uint32_t kVopSysAutoGatingCtrl = 0x0008u;
inline constexpr uint32_t kVopDspIfEn = 0x0028u;
inline constexpr uint32_t kVopDspIfCtrl = 0x002Cu;
inline constexpr uint32_t kVopDspIfPol = 0x0030u;
inline constexpr uint32_t kVopSysPdCtrl = 0x0034u;
inline constexpr uint32_t kVopVp0LineFlag = 0x0070u;

inline constexpr uint32_t kVopOvlCtrl = 0x0600u;
inline constexpr uint32_t kVopOvlLayerSel = 0x0604u;
inline constexpr uint32_t kVopOvlPortSel = 0x0608u;
inline constexpr uint32_t kVopVp0BgMixCtrl = 0x06E0u;
inline constexpr uint32_t kVopSmartDlyNum = 0x06F8u;

inline constexpr uint32_t kVopVp0Base = 0x0C00u;
inline constexpr uint32_t kVpDspCtrl = 0x00u;
inline constexpr uint32_t kVpMipiCtrl = 0x04u;
inline constexpr uint32_t kVpClkCtrl = 0x0Cu;
inline constexpr uint32_t kVpDspBg = 0x2Cu;
inline constexpr uint32_t kVpPreScanHtiming = 0x30u;
inline constexpr uint32_t kVpPostDspHactInfo = 0x34u;
inline constexpr uint32_t kVpPostDspVactInfo = 0x38u;
inline constexpr uint32_t kVpPostSclFactorYrgb = 0x3Cu;
inline constexpr uint32_t kVpPostSclCtrl = 0x40u;
inline constexpr uint32_t kVpDspHtotalHsEnd = 0x48u;
inline constexpr uint32_t kVpDspHactStEnd = 0x4Cu;
inline constexpr uint32_t kVpDspVtotalVsEnd = 0x50u;
inline constexpr uint32_t kVpDspVactStEnd = 0x54u;

inline constexpr uint32_t kVopEsmart0Base = 0x1800u;
inline constexpr uint32_t kSmartCtrl0 = 0x00u;
inline constexpr uint32_t kSmartCtrl1 = 0x04u;
inline constexpr uint32_t kSmartAxiCtrl = 0x08u;
inline constexpr uint32_t kSmartReg0Ctrl = 0x10u;
inline constexpr uint32_t kSmartReg0YrgbMst = 0x14u;
inline constexpr uint32_t kSmartReg0Vir = 0x1Cu;
inline constexpr uint32_t kSmartReg0ActInfo = 0x20u;
inline constexpr uint32_t kSmartReg0DspInfo = 0x24u;
inline constexpr uint32_t kSmartReg0DspSt = 0x28u;
inline constexpr uint32_t kSmartReg0SclCtrl = 0x30u;
inline constexpr uint32_t kSmartColorKeyCtrl = 0xD0u;

inline constexpr uint32_t kVopCfgDoneGlb = 1u << 15;
inline constexpr uint32_t kVopAutoGatingEn = 1u << 31;
inline constexpr uint32_t kVopSysPdAllMask = 0x1Fu | (1u << 7); /* CLUSTER0..3 + ESMART */
inline constexpr uint32_t kVopDspIfEnHdmi0 = 1u << 3;
inline constexpr uint32_t kVopDspIfPolCfgDoneImd = 1u << 28;
inline constexpr uint32_t kVopOvlLayerSelRegdoneImd = 1u << 28;
inline constexpr uint32_t kVopOutModeAaaa = 15u; /* ROCKCHIP_OUT_MODE_AAAA (VP0 10-bit capable) */
inline constexpr uint32_t kVopEsmart0LayerSelId = 2u;
inline constexpr uint32_t kVopVp0BgDlySdr = 54u;
inline constexpr uint32_t kVopEsmart0Dly = 23u;

struct VideoTiming {
    uint32_t pclk_hz;
    uint16_t hdisplay;
    uint16_t hsync_start;
    uint16_t hsync_end;
    uint16_t htotal;
    uint16_t vdisplay;
    uint16_t vsync_start;
    uint16_t vsync_end;
    uint16_t vtotal;
    uint8_t vic;
};

/* CEA-861 VIC 16: 1920x1080@60Hz (+HSync, +VSync, 148.5 MHz pixel clock). */
inline constexpr VideoTiming kTiming1080p60{
    148500000u, 1920u, 2008u, 2052u, 2200u, 1080u, 1084u, 1089u, 1125u, 16u,
};

constexpr uint32_t vop2_htotal_hs_end(const VideoTiming &t) noexcept {
    const uint32_t hs_len = static_cast<uint32_t>(t.hsync_end - t.hsync_start);
    return (static_cast<uint32_t>(t.htotal) << 16) | hs_len;
}

constexpr uint32_t vop2_hact_st_end(const VideoTiming &t) noexcept {
    const uint32_t hact_st = static_cast<uint32_t>(t.htotal - t.hsync_start);
    const uint32_t hact_end = hact_st + t.hdisplay;
    return (hact_st << 16) | hact_end;
}

constexpr uint32_t vop2_vtotal_vs_end(const VideoTiming &t) noexcept {
    const uint32_t vs_len = static_cast<uint32_t>(t.vsync_end - t.vsync_start);
    return (static_cast<uint32_t>(t.vtotal) << 16) | vs_len;
}

constexpr uint32_t vop2_vact_st_end(const VideoTiming &t) noexcept {
    const uint32_t vact_st = static_cast<uint32_t>(t.vtotal - t.vsync_start);
    const uint32_t vact_end = vact_st + t.vdisplay;
    return (vact_st << 16) | vact_end;
}

constexpr uint32_t vop2_pre_scan_htiming(const VideoTiming &t, uint32_t bg_dly) noexcept {
    const uint32_t hs_len = static_cast<uint32_t>(t.hsync_end - t.hsync_start);
    return ((bg_dly + (static_cast<uint32_t>(t.hdisplay) >> 1) - 1u) << 16) | hs_len;
}

constexpr uint32_t vop2_act_dsp_info(uint32_t w, uint32_t h) noexcept {
    return ((h - 1u) << 16) | ((w - 1u) & 0xFFFFu);
}

constexpr uint32_t vop2_vir_stride_words(uint32_t stride_bytes) noexcept {
    return (stride_bytes + 3u) / 4u;
}

/* Build a CEA-861-G 17-byte AVI InfoFrame (3-byte header + checksum + 13 payload bytes) for RGB888. */
constexpr void build_avi_infoframe(uint8_t vic, uint8_t out[17]) noexcept {
    for (uint32_t i = 0u; i < 17u; ++i) out[i] = 0u;
    out[0] = 0x82u; /* Type: AVI InfoFrame */
    out[1] = 0x02u; /* Version 2 */
    out[2] = 0x0Du; /* Length: 13 payload bytes */
    out[4] = 0x10u; /* PB1: RGB (Y=0), Active Format Information present (A0=1) */
    out[5] = 0x28u; /* PB2: 16:9 picture aspect (M=2), Same as coded frame aspect (R=8) */
    out[6] = 0x00u; /* PB3: default quantization */
    out[7] = vic;   /* PB4: CEA-861 VIC (16 = 1920x1080@60Hz) */
    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 17u; ++i) sum += out[i];
    out[3] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

/* Pack 17-byte AVI InfoFrame into DW-HDMI-QP PKT_AVI_CONTENTS0..4 (matching Linux dw-hdmi-qp.c). */
constexpr void pack_dw_hdmi_qp_avi(const uint8_t avi[17], uint32_t out_regs[5]) noexcept {
    out_regs[0] = (static_cast<uint32_t>(avi[1]) << 8) | (static_cast<uint32_t>(avi[2]) << 16);
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t val = 0u;
        for (uint32_t j = 0u; j < 4u; ++j) {
            const uint32_t idx = i * 4u + j;
            if (idx >= 14u) break;
            val |= static_cast<uint32_t>(avi[idx + 3u]) << (8u * j);
        }
        out_regs[1u + i] = val;
    }
}

struct ClipRect {
    int32_t x, y, w, h;
};

/* Clip a (possibly partially off-screen) overlay source+destination rect pair against a canvas.
 * Preserves proportional source-to-destination scaling so edge cursors clip smoothly without disappearing. */
constexpr bool clip_overlay_rects(ClipRect src, ClipRect dst, uint32_t canvas_w, uint32_t canvas_h,
                                  ClipRect &out_src, ClipRect &out_dst) noexcept {
    if (src.w <= 0 || src.h <= 0 || dst.w <= 0 || dst.h <= 0 || canvas_w == 0u || canvas_h == 0u) return false;
    const int64_t cw = static_cast<int64_t>(canvas_w);
    const int64_t ch = static_cast<int64_t>(canvas_h);
    const int64_t dx0 = dst.x;
    const int64_t dy0 = dst.y;
    const int64_t dx1 = dx0 + dst.w;
    const int64_t dy1 = dy0 + dst.h;
    const int64_t cx0 = dx0 < 0 ? 0 : dx0;
    const int64_t cy0 = dy0 < 0 ? 0 : dy0;
    const int64_t cx1 = dx1 > cw ? cw : dx1;
    const int64_t cy1 = dy1 > ch ? ch : dy1;
    if (cx0 >= cx1 || cy0 >= cy1) return false;

    const int64_t s_x0 = static_cast<int64_t>(src.x) + ((cx0 - dx0) * src.w) / dst.w;
    const int64_t s_y0 = static_cast<int64_t>(src.y) + ((cy0 - dy0) * src.h) / dst.h;
    int64_t s_x1 = static_cast<int64_t>(src.x) + ((cx1 - dx0) * src.w + dst.w - 1) / dst.w;
    int64_t s_y1 = static_cast<int64_t>(src.y) + ((cy1 - dy0) * src.h + dst.h - 1) / dst.h;
    if (s_x1 > static_cast<int64_t>(src.x) + src.w) s_x1 = static_cast<int64_t>(src.x) + src.w;
    if (s_y1 > static_cast<int64_t>(src.y) + src.h) s_y1 = static_cast<int64_t>(src.y) + src.h;
    if (s_x1 <= s_x0 || s_y1 <= s_y0) return false;

    out_src = {static_cast<int32_t>(s_x0), static_cast<int32_t>(s_y0), static_cast<int32_t>(s_x1 - s_x0),
               static_cast<int32_t>(s_y1 - s_y0)};
    out_dst = {static_cast<int32_t>(cx0), static_cast<int32_t>(cy0), static_cast<int32_t>(cx1 - cx0),
               static_cast<int32_t>(cy1 - cy0)};
    return true;
}

} // namespace ravyn::rk3588_hdmi
