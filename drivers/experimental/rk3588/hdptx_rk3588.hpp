/* SPDX-License-Identifier: MIT */
#pragma once
/* RK3588 HDPTX Combo PHY (port 0) driver for HDMI TMDS (8 bpc, no FRL, 24 MHz reference clock).
 * Freestanding C++20, header-only, no heap allocation, no exceptions.
 *
 * Register accessors are passed separately for PHY, GRF, CRU and PMU1CRU:
 *   - uint32_t read(uint32_t offset)
 *   - void write(uint32_t offset, uint32_t value)
 *   - void delay_us(uint32_t us)    (called on the PHY accessor)
 *
 * Note on PHY register addressing (TRM Part 2 Section 27.4.2, pp.3164-3167):
 *   Register index N maps to byte offset 4 * N (e.g. CMN_REG0051 -> 0x0144, LANE_REG0303 -> 0x0C0C).
 */

#include <stddef.h>
#include <stdint.h>

namespace rk3588_hdptx {

/* Physical base addresses (TRM Part 1 Table 1-1 pp.17-19, CRU p.29, GRF p.685). */
inline constexpr uint32_t kHdptxPhy0Phys = 0xFED60000u;    /* Part 1 p.19: HDPTX Combo PHY0 (64 KB) */
inline constexpr uint32_t kHdptxPhy0GrfPhys = 0xFD5E0000u; /* Part 1 pp.17, 685: HDPTXPHY0_GRF (16 KB) */
inline constexpr uint32_t kCruPhys = 0xFD7C0000u;          /* Part 1 pp.18, 29: CRU_NS (32 KB) */
inline constexpr uint32_t kPmu1CruPhys = 0xFD7F0000u;      /* Part 1 pp.18, 29: PMU1_CRU (64 KB) */

/* CRU / PMU1CRU / GRF write-enable helper (upper 16 bits mask lower 16 bits, Part 1 pp.165, 200, 346, 953). */
inline constexpr uint32_t hi16_masked(uint32_t mask, uint32_t value) noexcept {
    return ((mask & 0xFFFFu) << 16) | (value & mask & 0xFFFFu);
}

/* CRU registers for HDPTX PHY0 APB clock and APB reset (TRM Part 1 pp.165, 200). */
inline constexpr uint32_t kCruGateCon72 = 0x0920u;        /* Part 1 p.165: CRU_GATE_CON72 */
inline constexpr uint32_t kCruGatePclkHdptx0 = 1u << 5;   /* Part 1 p.165: 1=gate/disable, 0=enable */
inline constexpr uint32_t kCruSoftrstCon72 = 0x0B20u;     /* Part 1 p.200: CRU_SOFTRST_CON72 */
inline constexpr uint32_t kCruRstPresetnHdptx0 = 1u << 5; /* Part 1 p.200: 1=reset, 0=release */

/* PMU1CRU registers for HDPTX PHY0 refclk and init/cmn/lane resets (TRM Part 1 pp.346, 350, 353). */
inline constexpr uint32_t kPmu1CruClkselCon12 = 0x0330u; /* Part 1 p.346: PMU1CRU_CLKSEL_CON12 */
inline constexpr uint32_t kPmu1CruRefSelMask = 1u << 11; /* Part 1 p.346: 0=xin_osc0_func(24M), 1=clk_ppll */
inline constexpr uint32_t kPmu1CruRefDivMask = 0x1Fu << 6; /* Part 1 p.346: divide by (div_con + 1) */
inline constexpr uint32_t kPmu1CruGateCon03 = 0x080Cu;     /* Part 1 p.350: PMU1CRU_GATE_CON03 */
inline constexpr uint32_t kPmu1CruGateRefXtal = 1u << 11;  /* Part 1 p.350: 1=gate/disable, 0=enable */
inline constexpr uint32_t kPmu1CruSoftrstCon03 = 0x0A0Cu;  /* Part 1 p.353: PMU1CRU_SOFTRST_CON03 */
inline constexpr uint32_t kPmu1CruRstLane = 1u << 13;      /* Part 1 p.353: resetn_hdptx0_lane (1=reset) */
inline constexpr uint32_t kPmu1CruRstCmn = 1u << 12;       /* Part 1 p.353: resetn_hdptx0_cmn  (1=reset) */
inline constexpr uint32_t kPmu1CruRstInit = 1u << 11;      /* Part 1 p.353: resetn_hdptx0_init (1=reset) */
inline constexpr uint32_t kPmu1CruRstAll = kPmu1CruRstLane | kPmu1CruRstCmn | kPmu1CruRstInit;

/* HDPTXPHY0_GRF registers (TRM Part 1 Section 6.23.2, pp.952-954). */
inline constexpr uint32_t kGrfCon0 = 0x0000u;              /* Part 1 p.953: HDPTXPHY_GRF_CON0 */
inline constexpr uint32_t kGrfRoRefClkSelMask = 3u << 10;  /* Part 1 p.953: 0=refclk_xtal */
inline constexpr uint32_t kGrfLcRefClkSelMask = 3u << 8;   /* Part 1 p.953: 0=refclk_xtal */
inline constexpr uint32_t kGrfPllEn = 1u << 7;             /* Part 1 p.953: PLL block enable */
inline constexpr uint32_t kGrfBiasEn = 1u << 6;            /* Part 1 p.953: Bias block enable */
inline constexpr uint32_t kGrfBgrEn = 1u << 5;             /* Part 1 p.953: Band Gap Reference enable */
inline constexpr uint32_t kGrfHdptxModeSel = 1u << 0;      /* Part 1 p.953: 0=HDMITX, 1=eDP/GRF */
inline constexpr uint32_t kGrfStatus0 = 0x0080u;           /* Part 1 p.954: HDPTXPHY_GRF_STATUS0 */
inline constexpr uint32_t kGrfStatusPllLockDone = 1u << 3; /* Part 1 p.954: o_pll_lock_done */
inline constexpr uint32_t kGrfStatusPhyClkRdy = 1u << 2;   /* Part 1 p.954: o_phy_clk_rdy */
inline constexpr uint32_t kGrfStatusPhyRdy = 1u << 1;      /* Part 1 p.954: o_phy_rdy */
inline constexpr uint32_t kGrfStatusSbRdy = 1u << 0;       /* Part 1 p.954: o_sb_rdy */

/* HDPTX PHY CMN registers (TRM Part 2 Section 27.4, pp.3164-3181; Table 27-5 pp.3222-3230). */
inline constexpr uint32_t kCmnReg003C = 0x00F0u;       /* Part 2 p.3171: ana_lcpll_reserved */
inline constexpr uint32_t kCmnLcpllRsvdBit7 = 1u << 7; /* Part 2 p.3227: Table 27-5 sets [7]=1 */

inline constexpr uint32_t kCmnReg0051 = 0x0144u; /* Part 2 p.3172: ropll_pms_mdiv_rbr [7:0] */
inline constexpr uint32_t kCmnReg0055 = 0x0154u; /* Part 2 pp.3172-3173: ropll_pms_mdiv_afc_rbr [7:0] */
inline constexpr uint32_t kCmnReg005A = 0x0168u; /* Part 2 p.3173: ropll_pms_sdiv_rbr [7:4], _hbr [3:0] */
inline constexpr uint32_t kCmnSdivRbrMask = 0xFu << 4; /* Part 2 p.3173: [7:4] */
inline constexpr uint32_t kCmnSdivRbrShift = 4u;

inline constexpr uint32_t kCmnReg005E = 0x0178u;    /* Part 2 p.3174: SDM enable & SDC fractional enable */
inline constexpr uint32_t kCmnRopllSdmEn = 1u << 6; /* Part 2 p.3174: ana_ropll_sdm_en */
inline constexpr uint32_t kCmnRopllSdcFracEnRbr = 1u << 3; /* Part 2 p.3174: ropll_sdc_fractional_en_rbr */

inline constexpr uint32_t kCmnReg0060 = 0x0180u; /* Part 2 p.3174: ropll_sdm_denominator_rbr [7:0] */
inline constexpr uint32_t kCmnReg0064 = 0x0190u; /* Part 2 pp.3174-3175: ropll_sdm_numerator_sign_rbr [3] */
inline constexpr uint32_t kCmnSdmNumSignRbr = 1u << 3; /* Part 2 p.3175: 0=positive, 1=negative */
inline constexpr uint32_t kCmnReg0065 = 0x0194u;       /* Part 2 p.3175: ropll_sdm_numerator_rbr [7:0] */

inline constexpr uint32_t kCmnReg0069 = 0x01A4u; /* Part 2 p.3175: PI phase/step & ropll_sdc_n_rbr [2:0] */
inline constexpr uint32_t kCmnSdmPhNumSelMask = 1u << 5; /* Part 2 p.3175: 0=8-phase, 1=4-phase */
inline constexpr uint32_t kCmnSdmPiStepMask = 3u << 3;   /* Part 2 p.3175: 00=1-step(16-phase) */
inline constexpr uint32_t kCmnSdcNRbrMask = 7u << 0;     /* Part 2 p.3175: ropll_sdc_n_rbr [2:0] */

inline constexpr uint32_t kCmnReg006C = 0x01B0u; /* Part 2 p.3175: ropll_sdc_numerator_rbr [5:0] */
inline constexpr uint32_t kCmnReg0070 = 0x01C0u; /* Part 2 pp.3175-3176: ropll_sdc_denominator_rbr [5:0] */
inline constexpr uint32_t kCmnReg0074 = 0x01D0u; /* Part 2 p.3176: ropll_sdc_ndiv_rstn & ropll_ssc_en */
inline constexpr uint32_t kCmnRopllSdcNdivRstn = 1u << 2; /* Part 2 p.3176: reset value 1 */
inline constexpr uint32_t kCmnOvrdRopllSscEn = 1u << 1;   /* Part 2 p.3176: override for ropll_ssc_en */
inline constexpr uint32_t kCmnRopllSscEn = 1u << 0;       /* Part 2 p.3176: 0=disable SSC */

inline constexpr uint32_t kCmnReg0081 = 0x0204u;        /* Part 2 p.3176: clock distribution control */
inline constexpr uint32_t kCmnCdTxSerRateSel = 1u << 3; /* Part 2 pp.3176, 3226: 0=TMDS, 1=FRL */
inline constexpr uint32_t kCmnCdHsclkWestEn = 1u << 1;  /* Part 2 pp.3176, 3225: Table 27-5 sets 0 */
inline constexpr uint32_t kCmnCdHsclkEastEn = 1u << 0;  /* Part 2 pp.3176, 3225: Table 27-5 sets 1 */

inline constexpr uint32_t kCmnReg0082 = 0x0208u; /* Part 2 pp.3176-3177: ana_pll_cd_vreg_gain_ctrl [3:0] */
inline constexpr uint32_t kCmnCdVregGainMask = 0xFu << 0;
inline constexpr uint32_t kCmnCdVregGainVal = 0x4u; /* Part 2 p.3227: 1.059x */

inline constexpr uint32_t kCmnReg0083 = 0x020Cu; /* Part 2 p.3177: ana_pll_cd_vreg_ictrl [6:5] */
inline constexpr uint32_t kCmnCdVregIctrlMask = 3u << 5;
inline constexpr uint32_t kCmnCdVregIctrlVal = 1u << 5; /* Part 2 pp.3177, 3227: default */

inline constexpr uint32_t kCmnReg0084 = 0x0210u;       /* Part 2 pp.3177-3178: pll_lcro_clk_sel [5] */
inline constexpr uint32_t kCmnPllLcroClkSel = 1u << 5; /* Part 2 p.3227: Table 27-5 sets 1 */

inline constexpr uint32_t kCmnReg0085 = 0x0214u; /* Part 2 p.3178: ana_pll_sync_loss_det_mode [1:0] */
inline constexpr uint32_t kCmnSyncLossDetMask = 3u << 0;
inline constexpr uint32_t kCmnSyncLossDet4UiDiv40 = 3u << 0; /* Part 2 pp.3178, 3227 */

inline constexpr uint32_t kCmnReg0086 = 0x0218u;          /* Part 2 p.3178: Pixel Clock Generator (PCG) */
inline constexpr uint32_t kCmnPcgPostdivMask = 0xFu << 4; /* Part 2 p.3178: same as PLL sdiv */
inline constexpr uint32_t kCmnPcgPostdivShift = 4u;
inline constexpr uint32_t kCmnPcgClkSelMask = 7u << 1; /* Part 2 p.3178: 3'b000 = 8-bit color depth */
inline constexpr uint32_t kCmnPcgClkSel8Bit = 0u << 1; /* Part 2 pp.3178, 3230 */
inline constexpr uint32_t kCmnPcgClkEn = 1u << 0;      /* Part 2 pp.3178, 3230 */

inline constexpr uint32_t kCmnReg0087 = 0x021Cu;   /* Part 2 p.3178: FRL mode & TX HS clock enable */
inline constexpr uint32_t kCmnFrlModeEn = 1u << 3; /* Part 2 pp.3178, 3226: 0=TMDS, 1=FRL */
inline constexpr uint32_t kCmnTxHsClkEn = 1u << 2; /* Part 2 pp.3178, 3225: 1=enable */

inline constexpr uint32_t kCmnReg0089 = 0x0224u;        /* Part 2 p.3179: cmn_lcpll_alone_mode [1] */
inline constexpr uint32_t kCmnLcpllAloneMode = 1u << 1; /* Part 2 pp.3179, 3226: 0 for ROPLL mode */

inline constexpr uint32_t kCmnReg0095 = 0x0254u;        /* Part 2 p.3179: dp_tx_link_bw [1:0] */
inline constexpr uint32_t kCmnDpTxLinkBwMask = 3u << 0; /* Part 2 pp.3179, 3225: 0=RBR register set */

inline constexpr uint32_t kCmnReg0097 = 0x025Cu;   /* Part 2 p.3179: dig_clk_sel [1] */
inline constexpr uint32_t kCmnDigClkSel = 1u << 1; /* Part 2 pp.3222, 3230, 3246: 1=ROPLL alone */

inline constexpr uint32_t kCmnReg0099 = 0x0264u;   /* Part 2 pp.3179-3180: ssc_en [7:6], ropll_alone [2] */
inline constexpr uint32_t kCmnSscEnMask = 3u << 6; /* Part 2 p.3180: 0=SSC off */
inline constexpr uint32_t kCmnRopllAloneMode = 1u << 2; /* Part 2 pp.3180, 3226: 1=ROPLL alone */

inline constexpr uint32_t kCmnReg009A = 0x0268u;    /* Part 2 p.3180: hs_speed_sel [0] */
inline constexpr uint32_t kCmnHsSpeedSel = 1u << 0; /* Part 2 p.3227: 1=Div10 clock output */

inline constexpr uint32_t kCmnReg009B = 0x026Cu;    /* Part 2 p.3180: ls_speed_sel [4] */
inline constexpr uint32_t kCmnLsSpeedSel = 1u << 4; /* Part 2 p.3227: 0=Div40/Div36 clock output */

inline constexpr uint32_t kCmnReg009F = 0x027Cu; /* Part 2 pp.3181, 3252: PCS bias/reset overrides */
inline constexpr uint32_t kCmnPcsPowerOffVal =
    0xAAu; /* Part 2 p.3252: ovrd=1, val=0 for bias/cmn/init/lane */

inline constexpr uint32_t kCmnReg00A0 = 0x0280u;      /* Part 2 pp.3181, 3252: PCS PLL enable override */
inline constexpr uint32_t kCmnOvrdPcsPllEn = 1u << 6; /* Part 2 pp.3181, 3252 */
inline constexpr uint32_t kCmnPcsPllEn = 1u << 5;     /* Part 2 pp.3181, 3252 */

/* HDPTX PHY INTOP (Lane Top) registers (TRM Part 2 pp.3166, 3191-3193; Table 27-5 pp.3222-3230). */
inline constexpr uint32_t kIntopReg0200 = 0x0800u; /* Part 2 pp.3191-3192: protocol_sel [2], tmds_frl [1] */
inline constexpr uint32_t kIntopProtocolSelHdmi = 1u << 2; /* Part 2 p.3222: 1=HDMI mode */
inline constexpr uint32_t kIntopHdmiTmdsSel = 1u << 1;     /* Part 2 p.3229: 1=TMDS mode */

inline constexpr uint32_t kIntopReg0201 = 0x0804u; /* Part 2 pp.3192, 3229: clk_user_pat[39:32] */
inline constexpr uint32_t kIntopReg0202 = 0x0808u; /* Part 2 p.3229: clk_user_pat[31:24] (omitted p.3166) */
inline constexpr uint32_t kIntopReg0203 = 0x080Cu; /* Part 2 pp.3192, 3229: clk_user_pat[23:16] */
inline constexpr uint32_t kIntopReg0204 = 0x0810u; /* Part 2 pp.3192, 3229: clk_user_pat[15:8] */
inline constexpr uint32_t kIntopReg0205 = 0x0814u; /* Part 2 pp.3192, 3229: clk_user_pat[7:0] */

inline constexpr uint32_t kIntopReg0206 = 0x0818u; /* Part 2 pp.3192-3193: data_bus_width [2:1], sel [0] */
inline constexpr uint32_t kIntopDataBusWidthMask = 3u << 1;
inline constexpr uint32_t kIntopDataBusWidth40 = 3u << 1; /* Part 2 p.3225: 0x3 = 40-bit data bus */
inline constexpr uint32_t kIntopBusWidthSel40 = 1u << 0;  /* Part 2 pp.3193, 3225: 1 = 36/40-bit bus */

inline constexpr uint32_t kIntopReg0207 = 0x081Cu; /* Part 2 pp.3193, 3230, 3251: lane_en [3:0] */
inline constexpr uint32_t kIntopLaneEnAll = 0xFu;  /* Part 2 p.3230: enable lanes 0..3 */

/* HDPTX PHY per-lane register bases and offsets (TRM Part 2 pp.3166-3167, 3193-3219). */
inline constexpr uint32_t kLaneBase =
    0x0C00u; /* Lane 0: 0x0C00, Lane 1: 0x1000, Lane 2: 0x1400, Lane 3: 0x1800 */
inline constexpr uint32_t kLaneStride = 0x0400u;
inline constexpr uint32_t kLaneCount = 4u;

inline constexpr uint32_t kLaneOffReg03 = 0x000Cu; /* Part 2 pp.3193,3200,3206,3213: tx_drv_lvl_ctrl [4:0] */
inline constexpr uint32_t kLaneDrvLvlMask = 0x1Fu;
inline constexpr uint32_t kLaneDrvLvlHdmi = 0x0Cu; /* Part 2 p.3224: Table 27-5 setting */

inline constexpr uint32_t kLaneOffReg07 =
    0x001Cu; /* Part 2 pp.3193,3200,3206,3213: accdrv_pol [6], ctrl [5:3] */
inline constexpr uint32_t kLaneAccdrvPolMask = 1u << 6; /* Part 2 pp.3224-3225: 0 for HDMI TMDS */
inline constexpr uint32_t kLaneAccdrvCtrlMask = 7u << 3;
inline constexpr uint32_t kLaneAccdrvCtrlHdmi = 4u << 3; /* Part 2 p.3225: 0x4 */

inline constexpr uint32_t kLaneOffReg0A =
    0x0028u; /* Part 2 pp.3194,3201,3207,3214: jeq_en [4], even_rbr [3:0] */
inline constexpr uint32_t kLaneJeqEn = 1u << 4; /* Part 2 p.3222: 1 */
inline constexpr uint32_t kLaneJeqEvenRbrMask = 0xFu;
inline constexpr uint32_t kLaneJeqValHdmi = 0x7u; /* Part 2 p.3223: 7 legs on */

inline constexpr uint32_t kLaneOffReg0C =
    0x0030u; /* Part 2 pp.3195-3196,3202-3203,3208-3209,3215: odd_rbr [3:0] */
inline constexpr uint32_t kLaneJeqOddRbrMask = 0xFu;

inline constexpr uint32_t kLaneOffReg10 =
    0x0040u; /* Part 2 pp.3197,3203-3204,3209-3210,3216: sync_loss [1:0] */
inline constexpr uint32_t kLaneSyncLossMask = 3u << 0;
inline constexpr uint32_t kLaneSyncLoss4UiDiv40 = 3u << 0; /* Part 2 pp.3226-3227 */

inline constexpr uint32_t kLaneOffReg11 =
    0x0044u; /* Part 2 pp.3197-3198,3204,3210,3216-3217: ser_40bit_en_rbr [3] */
inline constexpr uint32_t kLaneSer40BitEnRbr = 1u << 3; /* Part 2 pp.3227-3228: 1=40-bit */

inline constexpr uint32_t kLaneOffReg12 =
    0x0048u; /* Part 2 pp.3198,3204-3205,3210-3211,3217: ser_rate_sel_rbr [5] */
inline constexpr uint32_t kLaneSerRateSelRbr = 1u << 5; /* Part 2 p.3228: 0=HDMI TMDS (20/40-bit) */

inline constexpr uint32_t kLaneOffReg16 =
    0x0058u; /* Part 2 pp.3199,3205,3211,3218: ser_vreg_gain_ctrl [3:0] */
inline constexpr uint32_t kLaneSerVregGainMask = 0xFu;
inline constexpr uint32_t kLaneSerVregGainHdmi = 0x2u; /* Part 2 p.3226: 1.035x */

inline constexpr uint32_t kLaneOffReg1B = 0x006Cu;       /* Part 2 pp.3199,3205,3211,3218: ana_tx_reserved */
inline constexpr uint32_t kLaneAnaTxReservedHdmi = 0x1u; /* Part 2 p.3226 (fixes 0x014C/0x018C typos) */

inline constexpr uint32_t kLane3Reg061E = 0x1878u;            /* Part 2 p.3218: HDPTXPHY_LANE_REG061E */
inline constexpr uint32_t kLane3HdmiTmdsClkLaneSel = 1u << 3; /* Part 2 pp.3218, 3229: lane 3 drives clock */

/* Clock and PLL constants grounded in TRM Part 2 Chapter 27. */
inline constexpr uint32_t kRefClkKhz = 24'000u;        /* Part 2 p.3161, Part 1 p.30: 24 MHz oscillator */
inline constexpr uint32_t kMinTmdsKhz = 25'000u;       /* Part 2 p.3161: 25 MHz minimum pixel clock */
inline constexpr uint32_t kMaxTmdsKhz = 594'000u;      /* Part 2 p.3161: 594 MHz maximum pixel clock */
inline constexpr uint32_t kHdmi20ThreshKhz = 340'000u; /* HDMI 2.0 1:40 clock ratio threshold (>340 MHz) */

/* Proven HDPTX ROPLL post-IQ frequency band from Table 27-9 (Part 2 pp.3246-3247):
 *   HBR/HBR2 = 2700 MHz (112.5 * 24 MHz), RBR = 3240 MHz (135.0 * 24 MHz).
 * Half-rate DDR serializer: bit_rate = 10 * tmds_khz, f_half = 5 * tmds_khz, f_pll = sdiv * 5 * tmds_khz. */
inline constexpr uint32_t kRopllMinKhz = 2'700'000u;
inline constexpr uint32_t kRopllMaxKhz = 3'240'000u;
inline constexpr uint32_t kRopllCenterKhz = 2'970'000u;
inline constexpr uint32_t kSdcTargetMult = 24u; /* f_SDC = 24 * f_REF = 576 MHz (all Ch.27 examples) */
inline constexpr uint32_t kPiPhaseSteps = 16u;  /* Part 2 p.3175: 8-phase, 1-step (16-phase) */
inline constexpr uint32_t kMaxErrPpm = 500u;    /* Max allowed frequency error (0.05%, HDMI allows 0.5%) */

/* 40-bit TMDS clock lane user patterns (Part 2 p.3192, Table 27-5 p.3229):
 *   1:40 (>340 MHz, HDMI 2.0): 20 zeros + 20 ones -> 0x00_00_0F_FF_FF (Table 27-5 p.3229).
 *   1:10 (<=340 MHz, HDMI 1.4): 4x (5 zeros + 5 ones) -> 0x07_C1_F0_7C_1F. */
inline constexpr uint64_t kClkPat1To40 = 0x00000FFFFFull;
inline constexpr uint64_t kClkPat1To10 = 0x07C1F07C1Full;

enum class Error : uint8_t {
    kOk = 0,
    kRateOutOfRange,   /* Target TMDS clock outside TRM 25..594 MHz range */
    kNoValidPll,       /* No documented sdiv/mdiv/SDM/SDC combination meets TRM limits */
    kPllLockTimeout,   /* HDPTXPHY_GRF_STATUS0[3] o_pll_lock_done did not assert in time */
    kLaneReadyTimeout, /* HDPTXPHY_GRF_STATUS0[1] o_phy_rdy did not assert in time */
};

struct Pll {
    uint32_t tmds_khz = 0;         /* Requested TMDS clock (kHz) */
    uint32_t actual_tmds_khz = 0;  /* Achieved TMDS clock rounded to nearest kHz */
    uint32_t pll_khz = 0;          /* Target ROPLL frequency sdiv * 5 * tmds_khz (kHz) */
    uint32_t err_ppm = 0;          /* Absolute frequency error in parts per million */
    uint8_t mdiv = 0;              /* CMN_REG0051 / CMN_REG0055: main & AFC divider (1..255) */
    uint8_t sdiv = 0;              /* Post divider value: 1, 2, 3, 4, 5, 6, or 8 (no /7) */
    uint8_t sdiv_code = 0;         /* CMN_REG005A[7:4] / CMN_REG0086[7:4]: 0..5, 7 */
    uint8_t sdm_den = 0;           /* CMN_REG0060: SDM denominator lc (2..255, lc > |k| + 1) */
    uint8_t sdm_num = 0;           /* CMN_REG0065: |k| magnitude (0..255) */
    bool sdm_neg = false;          /* CMN_REG0064[3]: 1=negative, 0=positive */
    uint8_t sdc_n_code = 0;        /* CMN_REG0069[2:0]: 0 (/4/3), 1 (/5/4), 2 (/6/5) */
    uint8_t sdc_num = 0;           /* CMN_REG006C[5:0]: SDC numerator (0..63) */
    uint8_t sdc_den = 0;           /* CMN_REG0070[5:0]: SDC denominator (1..63) */
    bool sdc_frac_en = false;      /* CMN_REG005E[3]: 1=fractional SDC, 0=integer */
    bool clock_ratio_1_40 = false; /* True when tmds_khz > 340 MHz (HDMI 2.0 1:40 clock lane) */
};

namespace detail {

inline constexpr uint64_t gcd_u64(uint64_t a, uint64_t b) noexcept {
    while (b != 0u) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

inline constexpr uint64_t abs_diff(uint64_t a, uint64_t b) noexcept {
    return a >= b ? (a - b) : (b - a);
}

/* Reconstruct achieved ROPLL frequency in Hz from register fields using the TRM-verified PI-SDM equation:
 *   div_sdc = (sdc_n_code + 4) - sdc_num / sdc_den
 *   f_pll   = f_ref * (mdiv + (mdiv / div_sdc) * (signed_k / (16 * sdm_den)))
 * Verified exact to 0 Hz across all six Chapter 27 and Chapter 14 TRM ROPLL configurations. */
inline constexpr bool compute_pll_hz(const Pll &p, uint64_t &out_hz) noexcept {
    out_hz = 0u;
    if (p.mdiv == 0u || p.sdiv == 0u || p.sdm_den == 0u || p.sdc_den == 0u) return false;
    if (p.sdc_n_code > 2u) return false;
    const uint64_t n = static_cast<uint64_t>(p.sdc_n_code) + 4u;
    if (p.sdc_frac_en && p.sdc_num >= p.sdc_den) return false;

    const uint64_t f_ref_hz = static_cast<uint64_t>(kRefClkKhz) * 1000u;
    const uint64_t base_hz = f_ref_hz * p.mdiv;
    if (p.sdm_num == 0u) {
        out_hz = base_hz;
        return true;
    }

    const uint64_t sdc_num_eff = p.sdc_frac_en ? p.sdc_num : 0u;
    const uint64_t div_sdc_num = n * p.sdc_den - sdc_num_eff;
    if (div_sdc_num == 0u) return false;

    /* delta_hz = f_ref_hz * mdiv * sdc_den * |k| / (div_sdc_num * 16 * sdm_den) */
    const uint64_t num = base_hz * p.sdc_den * p.sdm_num;
    const uint64_t den = div_sdc_num * kPiPhaseSteps * p.sdm_den;
    const uint64_t delta_hz = (num + den / 2u) / den;
    if (p.sdm_neg) {
        if (delta_hz >= base_hz) return false;
        out_hz = base_hz - delta_hz;
    } else {
        out_hz = base_hz + delta_hz;
    }
    return true;
}

inline constexpr bool solve_for_m(uint32_t tmds_khz, uint8_t sdiv, uint8_t sdiv_code, uint32_t mdiv,
                                  Pll &out) noexcept {
    if (mdiv < 73u || mdiv > 144u) return false; /* Keeps M/24 in (3, 6] -> sdc_n_code in {0, 1, 2} */

    const uint64_t target_pll_khz = static_cast<uint64_t>(tmds_khz) * 5u * sdiv;
    const uint64_t base_khz = static_cast<uint64_t>(mdiv) * kRefClkKhz;
    const bool neg = target_pll_khz < base_khz;
    const uint64_t abs_num_khz = abs_diff(target_pll_khz, base_khz);

    /* Avoid ambiguous integer SDC division (sdc_frac_en=0) whenever SDM is active (abs_num_khz != 0). */
    if (abs_num_khz != 0u && (mdiv % kSdcTargetMult) == 0u) return false;

    /* Solve SDC for div_sdc = mdiv / 24 = N - sdc_num / sdc_den, N in {4, 5, 6}. */
    uint8_t sdc_n_code = 0u;
    uint8_t sdc_num = 0u;
    uint8_t sdc_den = 1u;
    bool sdc_frac_en = false;
    if ((mdiv % kSdcTargetMult) == 0u) {
        const uint32_t n = mdiv / kSdcTargetMult;
        if (n < 4u || n > 6u) return false;
        sdc_n_code = static_cast<uint8_t>(n - 4u);
    } else {
        const uint32_t n = mdiv / kSdcTargetMult + 1u;
        if (n < 4u || n > 6u) return false;
        const uint32_t rem = n * kSdcTargetMult - mdiv; /* 1..23 */
        const uint32_t g = static_cast<uint32_t>(gcd_u64(rem, kSdcTargetMult));
        sdc_n_code = static_cast<uint8_t>(n - 4u);
        sdc_num = static_cast<uint8_t>(rem / g);
        sdc_den = static_cast<uint8_t>(kSdcTargetMult / g);
        if (sdc_num >= 64u || sdc_den == 0u || sdc_den >= 64u) return false; /* 6-bit [5:0] fields */
        sdc_frac_en = true;
    }

    /* With div_sdc = mdiv / 24 and 16 PI steps: k / lc = (f_pll - mdiv * 24000) / 36000. */
    constexpr uint64_t kSdmScaleKhz = (static_cast<uint64_t>(kRefClkKhz) * kSdcTargetMult) / kPiPhaseSteps;
    uint8_t best_k = 0u;
    uint8_t best_lc = 2u; /* Satisfies lc > |0 - 1| = 1 (TRM p.3174) */
    bool found = false;

    if (abs_num_khz == 0u) {
        found = true;
    } else {
        const uint64_t g = gcd_u64(abs_num_khz, kSdmScaleKhz);
        const uint64_t exact_k = abs_num_khz / g;
        const uint64_t exact_lc = kSdmScaleKhz / g;
        if (exact_k <= 255u && exact_lc >= 2u && exact_lc <= 255u && exact_lc > exact_k + 1u) {
            best_k = static_cast<uint8_t>(exact_k);
            best_lc = static_cast<uint8_t>(exact_lc);
            found = true;
        } else {
            uint64_t best_err_num = ~uint64_t{0u};
            uint64_t best_err_den = 1u;
            for (uint32_t lc = 2u; lc <= 255u; ++lc) {
                const uint64_t k = (abs_num_khz * lc + kSdmScaleKhz / 2u) / kSdmScaleKhz;
                if (k == 0u || k > 255u) continue;
                /* TRM p.3174 constraint with SSC=0: i_pll_sdm_lc > |signed_k - 1|. */
                if (lc <= k + 1u) continue;
                const uint64_t err_num = abs_diff(abs_num_khz * lc, k * kSdmScaleKhz);
                if (!found || err_num * best_err_den < best_err_num * lc) {
                    best_err_num = err_num;
                    best_err_den = lc;
                    best_k = static_cast<uint8_t>(k);
                    best_lc = static_cast<uint8_t>(lc);
                    found = true;
                }
            }
        }
    }
    if (!found) return false;

    Pll cand{};
    cand.tmds_khz = tmds_khz;
    cand.pll_khz = static_cast<uint32_t>(target_pll_khz);
    cand.mdiv = static_cast<uint8_t>(mdiv);
    cand.sdiv = sdiv;
    cand.sdiv_code = sdiv_code;
    cand.sdm_den = best_lc;
    cand.sdm_num = best_k;
    cand.sdm_neg = (best_k != 0u) && neg;
    cand.sdc_n_code = sdc_n_code;
    cand.sdc_num = sdc_num;
    cand.sdc_den = sdc_den;
    cand.sdc_frac_en = sdc_frac_en;
    cand.clock_ratio_1_40 = (tmds_khz > kHdmi20ThreshKhz);

    uint64_t actual_pll_hz = 0u;
    if (!compute_pll_hz(cand, actual_pll_hz)) return false;
    const uint64_t target_pll_hz = target_pll_khz * 1000u;
    const uint64_t diff_hz = abs_diff(actual_pll_hz, target_pll_hz);
    const uint64_t err_ppm = (diff_hz * 1'000'000u + target_pll_hz / 2u) / target_pll_hz;
    if (err_ppm > kMaxErrPpm) return false;

    cand.err_ppm = static_cast<uint32_t>(err_ppm);
    const uint64_t tmds_div = 5000u * static_cast<uint64_t>(sdiv);
    cand.actual_tmds_khz = static_cast<uint32_t>((actual_pll_hz + tmds_div / 2u) / tmds_div);
    out = cand;
    return true;
}

} // namespace detail

/* Compute ROPLL dividers for a target HDMI TMDS clock (8 bpc, 24 MHz reference).
 * Checks all manual limits: 25..594 MHz pixel clock (p.3161), documented post-dividers /1../6,/8 (p.3173),
 * Chapter 27 ROPLL frequency band 2700..3240 MHz (pp.3246-3247), 8-bit mdiv/SDM and 6-bit SDC bounds. */
inline constexpr Error pll_for(uint32_t tmds_khz, Pll &out) noexcept {
    out = Pll{};
    if (tmds_khz < kMinTmdsKhz || tmds_khz > kMaxTmdsKhz) {
        return Error::kRateOutOfRange;
    }

    /* Documented ropll_pms_sdiv_rbr codes (TRM Part 2 p.3173; 3'b110 is invalid /7). */
    struct SdivEntry {
        uint8_t code;
        uint8_t div;
    };
    constexpr SdivEntry kSdivs[7] = {
        {0u, 1u}, {1u, 2u}, {2u, 3u}, {3u, 4u}, {4u, 5u}, {5u, 6u}, {7u, 8u},
    };

    bool have_best = false;
    Pll best{};

    for (const SdivEntry &e : kSdivs) {
        const uint64_t f_pll_khz = static_cast<uint64_t>(tmds_khz) * 5u * e.div;
        if (f_pll_khz < kRopllMinKhz || f_pll_khz > kRopllMaxKhz) continue;

        /* Prefer nearest integer M (breaking ties upward like TRM HBR 112.5->113), then fall back
         * to floor/ceil so M % 24 == 0 with non-zero SDM is cleanly bypassed. */
        const uint32_t m_round = static_cast<uint32_t>((f_pll_khz + kRefClkKhz / 2u) / kRefClkKhz);
        const uint32_t m_floor = static_cast<uint32_t>(f_pll_khz / kRefClkKhz);
        const uint32_t m_ceil = m_floor + 1u;
        const uint32_t m_cands[3] = {m_round, m_floor, m_ceil};

        for (uint32_t m : m_cands) {
            Pll cand{};
            if (!detail::solve_for_m(tmds_khz, e.div, e.code, m, cand)) continue;
            const uint64_t cand_dist = detail::abs_diff(cand.pll_khz, kRopllCenterKhz);
            const uint64_t best_dist = detail::abs_diff(best.pll_khz, kRopllCenterKhz);
            if (!have_best || cand.err_ppm < best.err_ppm ||
                (cand.err_ppm == best.err_ppm && cand_dist < best_dist)) {
                best = cand;
                have_best = true;
            }
            if (cand.err_ppm == 0u) break;
        }
    }

    if (!have_best) return Error::kNoValidPll;
    out = best;
    return Error::kOk;
}

template <typename Phy, typename Grf = Phy, typename Cru = Phy, typename Pmu1Cru = Cru> class HdptxPhy {
  public:
    HdptxPhy(Phy &phy, Grf &grf, Cru &cru, Pmu1Cru &pmu1cru) noexcept
        : phy_(phy), grf_(grf), cru_(cru), pmu1cru_(pmu1cru) {}

    /* Configure and start HDPTX PHY0 in HDMI TMDS 40-bit mode (8 bpc, lane 3 clock).
     * On any failure the PHY is left powered off and held in reset. */
    Error start(uint32_t tmds_khz) noexcept {
        Pll pll{};
        const Error pll_err = pll_for(tmds_khz, pll);
        if (pll_err != Error::kOk) {
            stop();
            return pll_err;
        }

        /* 1. Power off any previous session cleanly (TRM Part 2 Section 27.6.3.5, p.3252). */
        stop();

        /* 2. Enable 24 MHz reference clock and APB clock, hold all resets asserted (Table 27-7 p.3238). */
        pmu1cru_.write(kPmu1CruClkselCon12, hi16_masked(kPmu1CruRefSelMask | kPmu1CruRefDivMask, 0u));
        pmu1cru_.write(kPmu1CruGateCon03, hi16_masked(kPmu1CruGateRefXtal, 0u));
        cru_.write(kCruGateCon72, hi16_masked(kCruGatePclkHdptx0, 0u));

        grf_.write(kGrfCon0, hi16_masked(kGrfRoRefClkSelMask | kGrfLcRefClkSelMask | kGrfPllEn | kGrfBiasEn |
                                             kGrfBgrEn | kGrfHdptxModeSel,
                                         0u));

        pmu1cru_.write(kPmu1CruSoftrstCon03, hi16_masked(kPmu1CruRstAll, kPmu1CruRstAll));
        cru_.write(kCruSoftrstCon72, hi16_masked(kCruRstPresetnHdptx0, kCruRstPresetnHdptx0));
        phy_.delay_us(kStepDelayUs);

        /* 3. Release APB reset while init/cmn/lane resets remain asserted (Table 27-7 p.3238). */
        cru_.write(kCruSoftrstCon72, hi16_masked(kCruRstPresetnHdptx0, 0u));
        phy_.delay_us(kStepDelayUs);

        /* 4. Program CMN, ROPLL, INTOP, and per-lane APB registers (Table 27-5 pp.3222-3230). */
        program_apb(pll);

        /* 5. Enable BGR and bias, then wait 10 us (Table 27-7 p.3238). */
        grf_.write(kGrfCon0, hi16_masked(kGrfBiasEn | kGrfBgrEn, kGrfBiasEn | kGrfBgrEn));
        phy_.delay_us(kStepDelayUs);

        /* 6. Release init_rstn, then wait 10 us (Table 27-7 p.3238, Part 1 p.353). */
        pmu1cru_.write(kPmu1CruSoftrstCon03, hi16_masked(kPmu1CruRstInit, 0u));
        phy_.delay_us(kStepDelayUs);

        /* 7. Enable PLL, then wait 10 us (Table 27-7 p.3238). */
        grf_.write(kGrfCon0, hi16_masked(kGrfPllEn, kGrfPllEn));
        phy_.delay_us(kStepDelayUs);

        /* 8. Release cmn_rstn and wait for o_pll_lock_done (Table 27-7 pp.3238-3239). */
        pmu1cru_.write(kPmu1CruSoftrstCon03, hi16_masked(kPmu1CruRstCmn, 0u));
        if (!wait_grf_status(kGrfStatusPllLockDone, kPllLockTimeoutUs)) {
            stop();
            return Error::kPllLockTimeout;
        }

        /* 9. Wait 10 us, release lane_rstn, and wait for o_phy_rdy (Table 27-7 p.3239). */
        phy_.delay_us(kStepDelayUs);
        pmu1cru_.write(kPmu1CruSoftrstCon03, hi16_masked(kPmu1CruRstLane, 0u));
        if (!wait_grf_status(kGrfStatusPhyRdy, kLaneReadyTimeoutUs)) {
            stop();
            return Error::kLaneReadyTimeout;
        }

        return Error::kOk;
    }

    /* True when both PLL lock and PHY lane-ready indications are asserted (Part 1 p.954). */
    bool locked() noexcept {
        constexpr uint32_t kReadyMask = kGrfStatusPllLockDone | kGrfStatusPhyRdy;
        return (grf_.read(kGrfStatus0) & kReadyMask) == kReadyMask;
    }

    /* Power off PHY lanes, PLL, bias, BGR, assert all resets, and gate clocks (Table 27-10 pp.3251-3252). */
    void stop() noexcept {
        const bool apb_clocked = (cru_.read(kCruGateCon72) & kCruGatePclkHdptx0) == 0u;
        const bool apb_released = (cru_.read(kCruSoftrstCon72) & kCruRstPresetnHdptx0) == 0u;
        if (apb_clocked && apb_released) {
            phy_.write(kIntopReg0207, 0u);
            phy_.write(kCmnReg009F, kCmnPcsPowerOffVal);
            phy_rmw(kCmnReg00A0, kCmnOvrdPcsPllEn | kCmnPcsPllEn, kCmnOvrdPcsPllEn);
            phy_.delay_us(kStepDelayUs);
        }

        /* Disable GRF PLL/bias/BGR enables and assert lane, cmn, init, and APB resets. */
        grf_.write(kGrfCon0, hi16_masked(kGrfPllEn | kGrfBiasEn | kGrfBgrEn, 0u));
        pmu1cru_.write(kPmu1CruSoftrstCon03, hi16_masked(kPmu1CruRstAll, kPmu1CruRstAll));
        cru_.write(kCruSoftrstCon72, hi16_masked(kCruRstPresetnHdptx0, kCruRstPresetnHdptx0));

        /* Gate APB and 24 MHz reference clocks while in OFF state (Table 27-1 p.3164). */
        cru_.write(kCruGateCon72, hi16_masked(kCruGatePclkHdptx0, kCruGatePclkHdptx0));
        pmu1cru_.write(kPmu1CruGateCon03, hi16_masked(kPmu1CruGateRefXtal, kPmu1CruGateRefXtal));
    }

  private:
    static constexpr uint32_t kStepDelayUs = 10u; /* Table 27-7 pp.3238-3239 */
    static constexpr uint32_t kPollIntervalUs = 10u;
    static constexpr uint32_t kPllLockTimeoutUs = 5000u;   /* Bounded wait (>60 us typical, p.2275) */
    static constexpr uint32_t kLaneReadyTimeoutUs = 5000u; /* Bounded wait (>200 us STANDBY, p.3164) */

    void phy_rmw(uint32_t offset, uint32_t mask, uint32_t value) noexcept {
        const uint32_t cur = phy_.read(offset);
        phy_.write(offset, (cur & ~mask) | (value & mask));
    }

    bool wait_grf_status(uint32_t bit, uint32_t timeout_us) noexcept {
        if ((grf_.read(kGrfStatus0) & bit) != 0u) return true;
        uint32_t elapsed = 0u;
        while (elapsed < timeout_us) {
            phy_.delay_us(kPollIntervalUs);
            elapsed += kPollIntervalUs;
            if ((grf_.read(kGrfStatus0) & bit) != 0u) return true;
        }
        return false;
    }

    void program_apb(const Pll &pll) noexcept {
        /* Protocol & PLL mode selection (Table 27-5 pp.3222, 3225-3226, 3229). */
        phy_rmw(kIntopReg0200, kIntopProtocolSelHdmi | kIntopHdmiTmdsSel,
                kIntopProtocolSelHdmi | kIntopHdmiTmdsSel);
        phy_rmw(kCmnReg0097, kCmnDigClkSel, kCmnDigClkSel);
        phy_rmw(kCmnReg0095, kCmnDpTxLinkBwMask, 0u); /* 0x0: apply *_rbr register bank */
        phy_rmw(kCmnReg0099, kCmnSscEnMask | kCmnRopllAloneMode, kCmnRopllAloneMode);
        phy_rmw(kCmnReg0089, kCmnLcpllAloneMode, 0u);

        /* Calculated ROPLL dividers in the *_rbr bank (Part 2 pp.3172-3176). */
        phy_.write(kCmnReg0051, pll.mdiv);
        phy_.write(kCmnReg0055, pll.mdiv);
        phy_rmw(kCmnReg005A, kCmnSdivRbrMask, static_cast<uint32_t>(pll.sdiv_code) << kCmnSdivRbrShift);
        phy_rmw(kCmnReg005E, kCmnRopllSdmEn | kCmnRopllSdcFracEnRbr,
                kCmnRopllSdmEn | (pll.sdc_frac_en ? kCmnRopllSdcFracEnRbr : 0u));
        phy_.write(kCmnReg0060, pll.sdm_den);
        phy_rmw(kCmnReg0064, kCmnSdmNumSignRbr, pll.sdm_neg ? kCmnSdmNumSignRbr : 0u);
        phy_.write(kCmnReg0065, pll.sdm_num);
        phy_rmw(kCmnReg0069, kCmnSdmPhNumSelMask | kCmnSdmPiStepMask | kCmnSdcNRbrMask, pll.sdc_n_code);
        phy_.write(kCmnReg006C, pll.sdc_num);
        phy_.write(kCmnReg0070, pll.sdc_den);
        phy_rmw(kCmnReg0074, kCmnRopllSdcNdivRstn | kCmnOvrdRopllSscEn | kCmnRopllSscEn,
                kCmnRopllSdcNdivRstn);

        /* CMN analog, clock distribution, and pixel clock generator (Table 27-5 pp.3225-3230). */
        phy_rmw(kCmnReg003C, kCmnLcpllRsvdBit7, kCmnLcpllRsvdBit7);
        phy_rmw(kCmnReg0081, kCmnCdTxSerRateSel | kCmnCdHsclkWestEn | kCmnCdHsclkEastEn, kCmnCdHsclkEastEn);
        phy_rmw(kCmnReg0082, kCmnCdVregGainMask, kCmnCdVregGainVal);
        phy_rmw(kCmnReg0083, kCmnCdVregIctrlMask, kCmnCdVregIctrlVal);
        phy_rmw(kCmnReg0084, kCmnPllLcroClkSel, kCmnPllLcroClkSel);
        phy_rmw(kCmnReg0085, kCmnSyncLossDetMask, kCmnSyncLossDet4UiDiv40);
        phy_rmw(kCmnReg0086, kCmnPcgPostdivMask | kCmnPcgClkSelMask | kCmnPcgClkEn,
                (static_cast<uint32_t>(pll.sdiv_code) << kCmnPcgPostdivShift) | kCmnPcgClkSel8Bit |
                    kCmnPcgClkEn);
        phy_rmw(kCmnReg0087, kCmnFrlModeEn | kCmnTxHsClkEn, kCmnTxHsClkEn);
        phy_rmw(kCmnReg009A, kCmnHsSpeedSel, kCmnHsSpeedSel);
        phy_rmw(kCmnReg009B, kCmnLsSpeedSel, 0u);

        /* Per-lane TX analog & 40-bit TMDS serializer settings (Table 27-5 pp.3222-3228). */
        for (uint32_t lane = 0u; lane < kLaneCount; ++lane) {
            const uint32_t base = kLaneBase + lane * kLaneStride;
            phy_rmw(base + kLaneOffReg03, kLaneDrvLvlMask, kLaneDrvLvlHdmi);
            phy_rmw(base + kLaneOffReg07, kLaneAccdrvPolMask | kLaneAccdrvCtrlMask, kLaneAccdrvCtrlHdmi);
            phy_rmw(base + kLaneOffReg0A, kLaneJeqEn | kLaneJeqEvenRbrMask, kLaneJeqEn | kLaneJeqValHdmi);
            phy_rmw(base + kLaneOffReg0C, kLaneJeqOddRbrMask, kLaneJeqValHdmi);
            phy_rmw(base + kLaneOffReg10, kLaneSyncLossMask, kLaneSyncLoss4UiDiv40);
            phy_rmw(base + kLaneOffReg11, kLaneSer40BitEnRbr, kLaneSer40BitEnRbr);
            phy_rmw(base + kLaneOffReg12, kLaneSerRateSelRbr, 0u);
            phy_rmw(base + kLaneOffReg16, kLaneSerVregGainMask, kLaneSerVregGainHdmi);
            phy_.write(base + kLaneOffReg1B, kLaneAnaTxReservedHdmi);
        }

        /* 40-bit TMDS clock lane pattern and lane 3 clock-lane assignment (Table 27-5 p.3229). */
        const uint64_t pat = pll.clock_ratio_1_40 ? kClkPat1To40 : kClkPat1To10;
        phy_.write(kIntopReg0201, static_cast<uint32_t>((pat >> 32) & 0xFFu));
        phy_.write(kIntopReg0202, static_cast<uint32_t>((pat >> 24) & 0xFFu));
        phy_.write(kIntopReg0203, static_cast<uint32_t>((pat >> 16) & 0xFFu));
        phy_.write(kIntopReg0204, static_cast<uint32_t>((pat >> 8) & 0xFFu));
        phy_.write(kIntopReg0205, static_cast<uint32_t>(pat & 0xFFu));
        phy_rmw(kLane3Reg061E, kLane3HdmiTmdsClkLaneSel, kLane3HdmiTmdsClkLaneSel);

        /* 40-bit data bus width and enable all four lanes (Table 27-5 pp.3225, 3230). */
        phy_rmw(kIntopReg0206, kIntopDataBusWidthMask | kIntopBusWidthSel40,
                kIntopDataBusWidth40 | kIntopBusWidthSel40);
        phy_rmw(kIntopReg0207, kIntopLaneEnAll, kIntopLaneEnAll);
    }

    Phy &phy_;
    Grf &grf_;
    Cru &cru_;
    Pmu1Cru &pmu1cru_;
};

} // namespace rk3588_hdptx
