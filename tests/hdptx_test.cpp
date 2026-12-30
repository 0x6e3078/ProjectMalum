/* SPDX-License-Identifier: MIT */
/* Behavioral register model and test suite for rk3588_hdptx (hdptx_rk3588.hpp). */

#include "hdptx_rk3588.hpp"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

using namespace rk3588_hdptx;

namespace {

int g_failures = 0;

void check_impl(bool cond, const char *expr, int line) {
    if (!cond) {
        fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        ++g_failures;
    }
}

#define CHECK(x) check_impl((x), #x, __LINE__)

/* Apply RK3588 hi16 write-enable semantics: bit (16+i) enables updating bit i. */
uint32_t apply_hi16(uint32_t cur, uint32_t val) {
    const uint32_t mask = (val >> 16) & 0xFFFFu;
    return (cur & ~mask) | (val & mask);
}

/* Complete behavioral hardware model of RK3588 HDPTX PHY0 + GRF + CRU + PMU1CRU.
 * Enforces TRM register reset values, clock gating, reset ordering, settle delays,
 * ROPLL math, and per-lane requirements; refuses lock/ready if any step is missing. */
struct Model {
    static constexpr uint32_t kPhyWords = 0x2000u / 4u;

    uint32_t phy_regs[kPhyWords]{};
    uint32_t grf_con0 = 0u;
    uint32_t grf_con1 = 0u;
    uint32_t cru_gate_con72 = 0u;
    uint32_t cru_softrst_con72 = 0u;
    uint32_t pmu1_clksel_con12 = 0u;
    uint32_t pmu1_gate_con03 = 0u;
    uint32_t pmu1_softrst_con03 = 0u;

    /* Timing and startup-sequence latch state. */
    uint64_t now_us = 0u;
    uint64_t bgr_bias_on_us = 0u;
    uint64_t init_released_us = 0u;
    uint64_t pll_en_on_us = 0u;
    uint64_t cmn_released_us = 0u;
    uint64_t pll_locked_us = 0u;
    uint64_t lane_released_us = 0u;

    bool bgr_bias_valid = false;
    bool init_ok = false;
    bool pll_en_ok = false;
    bool cmn_ok = false;
    bool lane_ok = false;
    bool saw_apb_poweroff = false;
    uint32_t violations = 0u;

    /* Computed physical outputs when PLL locks / lanes become ready. */
    uint64_t locked_pll_hz = 0u;
    uint64_t locked_tmds_hz = 0u;
    uint64_t locked_clk_lane_hz = 0u;

    /* Fault injection and timing knobs. */
    uint32_t pll_lock_latency_us = 60u;
    uint32_t lane_ready_latency_us = 200u;
    bool inject_no_lock = false;
    bool inject_lane_not_ready = false;

    Model() { reset_all(); }

    void reset_all() {
        grf_con0 = grf_con1 = cru_gate_con72 = cru_softrst_con72 = 0u;
        pmu1_clksel_con12 = pmu1_gate_con03 = pmu1_softrst_con03 = 0u;
        now_us = 0u;
        clear_fsm();
        reset_phy_regs();
        saw_apb_poweroff = false;
        violations = 0u;
    }

    void clear_fsm() {
        bgr_bias_valid = init_ok = pll_en_ok = cmn_ok = lane_ok = false;
        bgr_bias_on_us = init_released_us = pll_en_on_us = cmn_released_us = 0u;
        pll_locked_us = lane_released_us = locked_pll_hz = locked_tmds_hz = locked_clk_lane_hz = 0u;
    }

    /* Reset PHY APB registers to their documented TRM Part 2 reset values (pp.3164-3167). */
    void reset_phy_regs() {
        for (uint32_t &r : phy_regs)
            r = 0u;
        constexpr struct {
            uint32_t off;
            uint32_t val;
        } kResets[] = {
            {0x0000u, 0x04u}, {0x0024u, 0x0Cu}, {0x0028u, 0x83u}, {0x002Cu, 0x06u}, {0x00BCu, 0x04u},
            {0x00F4u, 0x40u}, {0x0138u, 0x34u}, {0x0144u, 0x7Du}, {0x014Cu, 0x7Du}, {0x0154u, 0x7Du},
            {0x0168u, 0x33u}, {0x0170u, 0x25u}, {0x0178u, 0x4Fu}, {0x0180u, 0x4Eu}, {0x018Cu, 0x4Eu},
            {0x0190u, 0x0Fu}, {0x0194u, 0x14u}, {0x01A4u, 0x02u}, {0x01B0u, 0x13u}, {0x01C0u, 0x18u},
            {0x01D0u, 0x05u}, {0x020Cu, 0x24u}, {0x0214u, 0x02u}, {0x0218u, 0x10u}, {0x0C40u, 0x02u},
            {0x1040u, 0x02u}, {0x1440u, 0x02u}, {0x1840u, 0x02u},
        };
        for (const auto &e : kResets)
            phy_regs[e.off / 4u] = e.val;
    }

    bool pclk_on() const { return (cru_gate_con72 & kCruGatePclkHdptx0) == 0u; }
    bool apb_in_reset() const { return (cru_softrst_con72 & kCruRstPresetnHdptx0) != 0u; }
    bool refclk_ok() const {
        const bool gated = (pmu1_gate_con03 & kPmu1CruGateRefXtal) != 0u;
        const bool sel_ok = (pmu1_clksel_con12 & kPmu1CruRefSelMask) == 0u;
        const bool div_ok = (pmu1_clksel_con12 & kPmu1CruRefDivMask) == 0u;
        const bool grf_ok = (grf_con0 & kGrfRoRefClkSelMask) == 0u;
        return !gated && sel_ok && div_ok && grf_ok;
    }
    bool init_rst() const { return (pmu1_softrst_con03 & kPmu1CruRstInit) != 0u; }
    bool cmn_rst() const { return (pmu1_softrst_con03 & kPmu1CruRstCmn) != 0u; }
    bool lane_rst() const { return (pmu1_softrst_con03 & kPmu1CruRstLane) != 0u; }
    bool bgr_bias_on() const { return (grf_con0 & (kGrfBiasEn | kGrfBgrEn)) == (kGrfBiasEn | kGrfBgrEn); }
    bool pll_en_on() const { return (grf_con0 & kGrfPllEn) != 0u; }

    uint32_t phy_reg(uint32_t off) const { return phy_regs[off / 4u]; }

    /* Decode PHY CMN/ROPLL registers into actual physical frequency, checking all TRM rules. */
    bool evaluate_ropll(uint64_t &out_pll_hz, uint64_t &out_tmds_hz) const {
        if (!refclk_ok()) return false;
        if ((grf_con0 & kGrfHdptxModeSel) != 0u) return false; /* Must be HDMI mode */
        if ((phy_reg(kIntopReg0200) & (kIntopProtocolSelHdmi | kIntopHdmiTmdsSel)) !=
            (kIntopProtocolSelHdmi | kIntopHdmiTmdsSel))
            return false;
        if ((phy_reg(kCmnReg0097) & kCmnDigClkSel) == 0u) return false;
        if ((phy_reg(kCmnReg0095) & kCmnDpTxLinkBwMask) != 0u) return false;
        if ((phy_reg(kCmnReg0099) & kCmnRopllAloneMode) == 0u) return false;
        if ((phy_reg(kCmnReg0099) & kCmnSscEnMask) != 0u) return false;
        if ((phy_reg(kCmnReg0089) & kCmnLcpllAloneMode) != 0u) return false;
        if ((phy_reg(kCmnReg003C) & kCmnLcpllRsvdBit7) == 0u) return false;
        if ((phy_reg(kCmnReg0081) & (kCmnCdTxSerRateSel | kCmnCdHsclkEastEn)) != kCmnCdHsclkEastEn)
            return false;
        if ((phy_reg(kCmnReg0082) & kCmnCdVregGainMask) != kCmnCdVregGainVal) return false;
        if ((phy_reg(kCmnReg0083) & 0x7Fu) != 0x24u) return false; /* ictrl=1 and preserved ladder_sel=4 */
        if ((phy_reg(kCmnReg0084) & kCmnPllLcroClkSel) == 0u) return false;
        if ((phy_reg(kCmnReg0085) & kCmnSyncLossDetMask) != kCmnSyncLossDet4UiDiv40) return false;
        if ((phy_reg(kCmnReg0087) & (kCmnFrlModeEn | kCmnTxHsClkEn)) != kCmnTxHsClkEn) return false;
        if ((phy_reg(kCmnReg009A) & kCmnHsSpeedSel) == 0u) return false;
        if ((phy_reg(kCmnReg009B) & kCmnLsSpeedSel) != 0u) return false;
        if ((phy_reg(kCmnReg009F) & 0xFFu) != 0u) return false; /* PCS override not forcing off */
        if ((phy_reg(kCmnReg00A0) & kCmnOvrdPcsPllEn) != 0u) return false;
        if ((phy_reg(kCmnReg0074) & kCmnRopllSdcNdivRstn) == 0u) return false;
        if ((phy_reg(kCmnReg0074) & kCmnRopllSscEn) != 0u) return false;

        const uint32_t mdiv = phy_reg(kCmnReg0051) & 0xFFu;
        const uint32_t mdiv_afc = phy_reg(kCmnReg0055) & 0xFFu;
        if (mdiv == 0u || mdiv != mdiv_afc) return false;

        const uint32_t sdiv_code = (phy_reg(kCmnReg005A) & kCmnSdivRbrMask) >> kCmnSdivRbrShift;
        if (sdiv_code > 7u || sdiv_code == 6u) return false; /* 3'b110 invalid, bit 3 undocumented */
        const uint32_t sdiv = sdiv_code + 1u;

        /* Pixel clock generator postdiv must match PLL sdiv and be enabled for 8-bit depth (p.3178). */
        const uint32_t pcg = phy_reg(kCmnReg0086);
        if (((pcg & kCmnPcgPostdivMask) >> kCmnPcgPostdivShift) != sdiv_code) return false;
        if ((pcg & kCmnPcgClkSelMask) != kCmnPcgClkSel8Bit) return false;
        if ((pcg & kCmnPcgClkEn) == 0u) return false;

        const uint32_t reg5e = phy_reg(kCmnReg005E);
        if ((reg5e & kCmnRopllSdmEn) == 0u) return false;
        const bool sdc_frac = (reg5e & kCmnRopllSdcFracEnRbr) != 0u;

        const uint32_t sdm_den = phy_reg(kCmnReg0060) & 0xFFu;
        const bool sdm_neg = (phy_reg(kCmnReg0064) & kCmnSdmNumSignRbr) != 0u;
        const uint32_t sdm_num = phy_reg(kCmnReg0065) & 0xFFu;
        if (sdm_den <= sdm_num + 1u) return false; /* TRM p.3174 constraint */

        const uint32_t reg69 = phy_reg(kCmnReg0069);
        if ((reg69 & (kCmnSdmPhNumSelMask | kCmnSdmPiStepMask)) != 0u) return false; /* 16-phase PI */
        const uint32_t sdc_n_code = reg69 & kCmnSdcNRbrMask;
        if (sdc_n_code > 2u) return false;
        const uint32_t sdc_num = phy_reg(kCmnReg006C) & 0x3Fu;
        const uint32_t sdc_den = phy_reg(kCmnReg0070) & 0x3Fu;
        if (sdc_den == 0u || (sdc_frac && sdc_num >= sdc_den)) return false;

        Pll p{};
        p.mdiv = static_cast<uint8_t>(mdiv);
        p.sdiv = static_cast<uint8_t>(sdiv);
        p.sdiv_code = static_cast<uint8_t>(sdiv_code);
        p.sdm_den = static_cast<uint8_t>(sdm_den);
        p.sdm_num = static_cast<uint8_t>(sdm_num);
        p.sdm_neg = sdm_neg;
        p.sdc_n_code = static_cast<uint8_t>(sdc_n_code);
        p.sdc_num = static_cast<uint8_t>(sdc_num);
        p.sdc_den = static_cast<uint8_t>(sdc_den);
        p.sdc_frac_en = sdc_frac;

        uint64_t pll_hz = 0u;
        if (!detail::compute_pll_hz(p, pll_hz)) return false;
        if (pll_hz < static_cast<uint64_t>(kRopllMinKhz) * 1000u ||
            pll_hz > static_cast<uint64_t>(kRopllMaxKhz) * 1000u)
            return false;

        out_pll_hz = pll_hz;
        out_tmds_hz = pll_hz / (5u * static_cast<uint64_t>(sdiv));
        return true;
    }

    /* Validate all 4 lanes, 40-bit bus, and 40-bit clock lane pattern. */
    bool evaluate_lanes(uint64_t tmds_hz, uint64_t &out_clk_lane_hz) const {
        if ((phy_reg(kIntopReg0206) & 0x7u) != 0x7u) return false;
        if ((phy_reg(kIntopReg0207) & 0xFu) != 0xFu) return false;
        if ((phy_reg(kLane3Reg061E) & kLane3HdmiTmdsClkLaneSel) == 0u) return false;

        for (uint32_t lane = 0u; lane < kLaneCount; ++lane) {
            const uint32_t base = kLaneBase + lane * kLaneStride;
            if ((phy_reg(base + kLaneOffReg03) & kLaneDrvLvlMask) != kLaneDrvLvlHdmi) return false;
            if ((phy_reg(base + kLaneOffReg07) & (kLaneAccdrvPolMask | kLaneAccdrvCtrlMask)) !=
                kLaneAccdrvCtrlHdmi)
                return false;
            if ((phy_reg(base + kLaneOffReg0A) & (kLaneJeqEn | kLaneJeqEvenRbrMask)) !=
                (kLaneJeqEn | kLaneJeqValHdmi))
                return false;
            if ((phy_reg(base + kLaneOffReg0C) & kLaneJeqOddRbrMask) != kLaneJeqValHdmi) return false;
            if ((phy_reg(base + kLaneOffReg10) & kLaneSyncLossMask) != kLaneSyncLoss4UiDiv40) return false;
            if ((phy_reg(base + kLaneOffReg11) & kLaneSer40BitEnRbr) == 0u) return false;
            if ((phy_reg(base + kLaneOffReg12) & kLaneSerRateSelRbr) != 0u) return false;
            if ((phy_reg(base + kLaneOffReg16) & kLaneSerVregGainMask) != kLaneSerVregGainHdmi) return false;
            if ((phy_reg(base + kLaneOffReg1B) & 0xFFu) != kLaneAnaTxReservedHdmi) return false;
        }

        const uint64_t pat = (static_cast<uint64_t>(phy_reg(kIntopReg0201) & 0xFFu) << 32) |
                             (static_cast<uint64_t>(phy_reg(kIntopReg0202) & 0xFFu) << 24) |
                             (static_cast<uint64_t>(phy_reg(kIntopReg0203) & 0xFFu) << 16) |
                             (static_cast<uint64_t>(phy_reg(kIntopReg0204) & 0xFFu) << 8) |
                             static_cast<uint64_t>(phy_reg(kIntopReg0205) & 0xFFu);
        /* Count rising edges in the 40-bit repeating pattern to derive clock-lane frequency. */
        uint32_t rising = 0u;
        uint32_t ones = 0u;
        for (uint32_t b = 0u; b < 40u; ++b) {
            const uint32_t cur = static_cast<uint32_t>((pat >> b) & 1u);
            const uint32_t prev = static_cast<uint32_t>((pat >> ((b + 39u) % 40u)) & 1u);
            ones += cur;
            if (cur == 1u && prev == 0u) ++rising;
        }
        if (ones != 20u || (rising != 1u && rising != 4u)) return false;

        const uint64_t bit_rate_hz = tmds_hz * 10u;
        out_clk_lane_hz = (bit_rate_hz * rising) / 40u;
        return true;
    }

    uint32_t grf_status0() const {
        uint32_t st = 0u;
        if (cmn_ok && !inject_no_lock && now_us >= cmn_released_us + pll_lock_latency_us) {
            st |= kGrfStatusPllLockDone | kGrfStatusPhyClkRdy;
        }
        if (lane_ok && !inject_lane_not_ready && (st & kGrfStatusPllLockDone) != 0u &&
            now_us >= lane_released_us + lane_ready_latency_us) {
            st |= kGrfStatusPhyRdy;
        }
        return st;
    }

    bool is_fully_off() const {
        return !bgr_bias_on() && !pll_en_on() && init_rst() && cmn_rst() && lane_rst() && apb_in_reset() &&
               !pclk_on() && (pmu1_gate_con03 & kPmu1CruGateRefXtal) != 0u && grf_status0() == 0u;
    }

    /* Register handlers invoked by the separate block accessors. */
    uint32_t read_phy(uint32_t offset) {
        if (!pclk_on() || apb_in_reset() || (offset & 3u) != 0u || offset / 4u >= kPhyWords) {
            ++violations;
            return 0u;
        }
        return phy_regs[offset / 4u];
    }

    void write_phy(uint32_t offset, uint32_t val) {
        if (!pclk_on() || apb_in_reset() || (offset & 3u) != 0u || offset / 4u >= kPhyWords) {
            ++violations;
            return;
        }
        /* Power-off writes (lane_en=0, REG009F=0xAA, REG00A0 ovrd=1/val=0) are allowed while running. */
        const bool is_poweroff_reg =
            (offset == kIntopReg0207 && val == 0u) || (offset == kCmnReg009F) || (offset == kCmnReg00A0);
        if (!is_poweroff_reg && (!init_rst() || !cmn_rst() || !lane_rst())) {
            ++violations;
        }
        phy_regs[offset / 4u] = val;
        if (offset == kCmnReg00A0 && (phy_reg(kIntopReg0207) == 0u) &&
            (phy_reg(kCmnReg009F) == kCmnPcsPowerOffVal) &&
            ((val & (kCmnOvrdPcsPllEn | kCmnPcsPllEn)) == kCmnOvrdPcsPllEn)) {
            saw_apb_poweroff = true;
            cmn_ok = false;
            lane_ok = false;
        }
    }

    uint32_t read_grf(uint32_t offset) {
        if (offset == kGrfCon0) return grf_con0;
        if (offset == 0x0004u) return grf_con1;
        if (offset == kGrfStatus0) return grf_status0();
        ++violations;
        return 0u;
    }

    void write_grf(uint32_t offset, uint32_t val) {
        if (offset != kGrfCon0 && offset != 0x0004u) {
            ++violations;
            return;
        }
        if (offset == 0x0004u) {
            grf_con1 = apply_hi16(grf_con1, val);
            return;
        }
        const bool was_bgr = bgr_bias_on();
        const bool was_pll = pll_en_on();
        grf_con0 = apply_hi16(grf_con0, val);

        if (!bgr_bias_on()) {
            clear_fsm();
        } else if (!was_bgr) {
            bgr_bias_valid = init_rst() && cmn_rst() && lane_rst();
            bgr_bias_on_us = now_us;
        }

        if (!pll_en_on()) {
            pll_en_ok = false;
            cmn_ok = false;
            lane_ok = false;
        } else if (!was_pll) {
            pll_en_ok = init_ok && cmn_rst() && lane_rst() && (now_us >= init_released_us + 10u);
            pll_en_on_us = now_us;
        }
    }

    uint32_t read_cru(uint32_t offset) {
        if (offset == kCruGateCon72) return cru_gate_con72;
        if (offset == kCruSoftrstCon72) return cru_softrst_con72;
        ++violations;
        return 0u;
    }

    void write_cru(uint32_t offset, uint32_t val) {
        if (offset == kCruGateCon72) {
            cru_gate_con72 = apply_hi16(cru_gate_con72, val);
        } else if (offset == kCruSoftrstCon72) {
            cru_softrst_con72 = apply_hi16(cru_softrst_con72, val);
            if (apb_in_reset()) {
                reset_phy_regs();
            }
        } else {
            ++violations;
        }
    }

    uint32_t read_pmu1cru(uint32_t offset) {
        if (offset == kPmu1CruClkselCon12) return pmu1_clksel_con12;
        if (offset == kPmu1CruGateCon03) return pmu1_gate_con03;
        if (offset == kPmu1CruSoftrstCon03) return pmu1_softrst_con03;
        ++violations;
        return 0u;
    }

    void write_pmu1cru(uint32_t offset, uint32_t val) {
        if (offset == kPmu1CruClkselCon12) {
            pmu1_clksel_con12 = apply_hi16(pmu1_clksel_con12, val);
            if (!refclk_ok()) {
                cmn_ok = false;
                lane_ok = false;
            }
        } else if (offset == kPmu1CruGateCon03) {
            pmu1_gate_con03 = apply_hi16(pmu1_gate_con03, val);
            if (!refclk_ok()) {
                cmn_ok = false;
                lane_ok = false;
            }
        } else if (offset == kPmu1CruSoftrstCon03) {
            const bool prev_init = init_rst();
            const bool prev_cmn = cmn_rst();
            const bool prev_lane = lane_rst();
            pmu1_softrst_con03 = apply_hi16(pmu1_softrst_con03, val);

            if (init_rst()) {
                init_ok = false;
                pll_en_ok = false;
                cmn_ok = false;
                lane_ok = false;
            } else if (prev_init) {
                init_ok = bgr_bias_valid && bgr_bias_on() && cmn_rst() && lane_rst() &&
                          (now_us >= bgr_bias_on_us + 10u);
                init_released_us = now_us;
            }

            if (cmn_rst()) {
                cmn_ok = false;
                lane_ok = false;
            } else if (prev_cmn) {
                uint64_t pll_hz = 0u, tmds_hz = 0u;
                cmn_ok = pll_en_ok && pll_en_on() && lane_rst() && (now_us >= pll_en_on_us + 10u) &&
                         evaluate_ropll(pll_hz, tmds_hz);
                if (cmn_ok) {
                    locked_pll_hz = pll_hz;
                    locked_tmds_hz = tmds_hz;
                    cmn_released_us = now_us;
                    pll_locked_us = now_us + pll_lock_latency_us;
                }
            }

            if (lane_rst()) {
                lane_ok = false;
            } else if (prev_lane) {
                const bool locked_now = (grf_status0() & kGrfStatusPllLockDone) != 0u;
                uint64_t clk_lane_hz = 0u;
                lane_ok = cmn_ok && locked_now && (now_us >= pll_locked_us + 10u) &&
                          evaluate_lanes(locked_tmds_hz, clk_lane_hz);
                if (lane_ok) {
                    locked_clk_lane_hz = clk_lane_hz;
                    lane_released_us = now_us;
                }
            }
        } else {
            ++violations;
        }
    }
};

struct PhyAcc {
    Model &m;
    uint32_t read(uint32_t off) { return m.read_phy(off); }
    void write(uint32_t off, uint32_t v) { m.write_phy(off, v); }
    void delay_us(uint32_t us) { m.now_us += us; }
};
struct GrfAcc {
    Model &m;
    uint32_t read(uint32_t off) { return m.read_grf(off); }
    void write(uint32_t off, uint32_t v) { m.write_grf(off, v); }
};
struct CruAcc {
    Model &m;
    uint32_t read(uint32_t off) { return m.read_cru(off); }
    void write(uint32_t off, uint32_t v) { m.write_cru(off, v); }
};
struct Pmu1CruAcc {
    Model &m;
    uint32_t read(uint32_t off) { return m.read_pmu1cru(off); }
    void write(uint32_t off, uint32_t v) { m.write_pmu1cru(off, v); }
};

struct Harness {
    Model m{};
    PhyAcc phy{m};
    GrfAcc grf{m};
    CruAcc cru{m};
    Pmu1CruAcc pmu1{m};
    HdptxPhy<PhyAcc, GrfAcc, CruAcc, Pmu1CruAcc> dev{phy, grf, cru, pmu1};
};

/* --- 1. PLL math & manual limits --- */
void test_pll_math_and_limits() {
    Pll p{};

    /* 1080p60: 148.5 MHz -> sdiv=/4 (code 3), f_pll=2970 MHz, M=124, k=-1, lc=6, sdc=5/6 (N=6). */
    CHECK(pll_for(148'500u, p) == Error::kOk);
    CHECK(p.actual_tmds_khz == 148'500u);
    CHECK(p.err_ppm == 0u);
    CHECK(p.pll_khz == 2'970'000u);
    CHECK(p.mdiv == 124u && p.sdiv == 4u && p.sdiv_code == 3u);
    CHECK(p.sdm_neg && p.sdm_num == 1u && p.sdm_den == 6u);
    CHECK(p.sdc_frac_en && p.sdc_n_code == 2u && p.sdc_num == 5u && p.sdc_den == 6u);
    CHECK(!p.clock_ratio_1_40);

    /* 720p60: 74.25 MHz -> sdiv=/8 (code 7), f_pll=2970 MHz. */
    CHECK(pll_for(74'250u, p) == Error::kOk);
    CHECK(p.actual_tmds_khz == 74'250u && p.err_ppm == 0u);
    CHECK(p.sdiv == 8u && p.sdiv_code == 7u && p.mdiv == 124u);
    CHECK(!p.clock_ratio_1_40);

    /* 4K30: 297 MHz -> sdiv=/2 (code 1), f_pll=2970 MHz, still HDMI 1.4 1:10 clock ratio. */
    CHECK(pll_for(297'000u, p) == Error::kOk);
    CHECK(p.actual_tmds_khz == 297'000u && p.err_ppm == 0u);
    CHECK(p.sdiv == 2u && p.sdiv_code == 1u && p.mdiv == 124u);
    CHECK(!p.clock_ratio_1_40);

    /* 4K60: 594 MHz -> sdiv=/1 (code 0), f_pll=2970 MHz, HDMI 2.0 1:40 clock ratio. */
    CHECK(pll_for(594'000u, p) == Error::kOk);
    CHECK(p.actual_tmds_khz == 594'000u && p.err_ppm == 0u);
    CHECK(p.sdiv == 1u && p.sdiv_code == 0u && p.mdiv == 124u);
    CHECK(p.clock_ratio_1_40);

    /* 1080p59.94: 148.352 MHz -> exact rational SDM within 8-bit denominator (lc=225 <= 255). */
    CHECK(pll_for(148'352u, p) == Error::kOk);
    CHECK(p.actual_tmds_khz == 148'352u && p.err_ppm == 0u);
    CHECK(p.sdm_den > p.sdm_num + 1u);

    /* Exact TRM Table 27-9 cross-checks:
     *   162 MHz TMDS (sdiv=/4 -> 3240 MHz, RBR equivalent): M=135, sdc=3/8 (p.3246).
     *   108 MHz TMDS (sdiv=/5 -> 2700 MHz, HBR equivalent): M=113, sdc=7/24 (p.3247). */
    CHECK(pll_for(162'000u, p) == Error::kOk);
    CHECK(p.mdiv == 135u && p.sdm_num == 0u && p.sdc_num == 3u && p.sdc_den == 8u);
    CHECK(pll_for(108'000u, p) == Error::kOk);
    CHECK(p.err_ppm == 0u);

    /* Near M=120 (144 MHz -> M=120 integer; 143.9/144.1 MHz avoid ambiguous integer SDC). */
    CHECK(pll_for(144'000u, p) == Error::kOk);
    CHECK(p.mdiv == 120u && p.sdm_num == 0u && !p.sdc_frac_en);
    CHECK(pll_for(143'900u, p) == Error::kOk);
    CHECK(p.mdiv != 120u && p.sdc_frac_en && p.err_ppm <= kMaxErrPpm);
    CHECK(pll_for(144'100u, p) == Error::kOk);
    CHECK(p.mdiv != 120u && p.sdc_frac_en && p.err_ppm <= kMaxErrPpm);

    /* Out-of-range rates rejected per TRM p.3161 (25..594 MHz). */
    CHECK(pll_for(0u, p) == Error::kRateOutOfRange);
    CHECK(pll_for(24'999u, p) == Error::kRateOutOfRange);
    CHECK(pll_for(594'001u, p) == Error::kRateOutOfRange);

    /* 25.175 MHz and 27 MHz rejected: documented sdiv <= /8 cannot reach 2700..3240 MHz ROPLL band. */
    CHECK(pll_for(25'175u, p) == Error::kNoValidPll);
    CHECK(pll_for(27'000u, p) == Error::kNoValidPll);
    CHECK(pll_for(65'000u, p) == Error::kNoValidPll);
    CHECK(pll_for(340'000u, p) == Error::kNoValidPll);

    /* Sweep rates to verify manual register limits are NEVER violated (no sdiv /7, lc > |k|+1, 6-bit SDC). */
    for (uint32_t khz = 25'000u; khz <= 594'000u; khz += 750u) {
        if (pll_for(khz, p) == Error::kOk) {
            CHECK(p.sdiv_code <= 7u && p.sdiv_code != 6u);
            CHECK(p.mdiv >= 1u && p.mdiv <= 255u);
            CHECK(p.sdm_den >= 2u && p.sdm_den > static_cast<uint32_t>(p.sdm_num) + 1u);
            CHECK(p.sdc_n_code <= 2u);
            CHECK(p.sdc_den >= 1u && p.sdc_den <= 63u);
            CHECK(!p.sdc_frac_en || p.sdc_num < p.sdc_den);
            CHECK(p.pll_khz >= kRopllMinKhz && p.pll_khz <= kRopllMaxKhz);
            CHECK(p.err_ppm <= kMaxErrPpm);
        }
    }
}

/* --- 2. Happy path across all supported target rates, from dirty initial state --- */
void test_start_rates() {
    constexpr struct {
        uint32_t tmds_khz;
        uint64_t expected_clk_lane_hz;
    } kCases[] = {
        {148'500u, 148'500'000u},
        {74'250u, 74'250'000u},
        {297'000u, 297'000'000u},
        {594'000u, 148'500'000u}, /* HDMI 2.0 1:40 clock lane = tmds / 4 */
    };

    for (const auto &c : kCases) {
        Harness h;
        h.m.cru_gate_con72 = kCruGatePclkHdptx0;
        h.m.pmu1_gate_con03 = kPmu1CruGateRefXtal;
        h.m.pmu1_clksel_con12 = kPmu1CruRefSelMask | (3u << 6);
        h.m.grf_con0 = kGrfHdptxModeSel | (2u << 10);

        CHECK(h.dev.start(c.tmds_khz) == Error::kOk);
        CHECK(h.dev.locked());
        CHECK(h.m.violations == 0u);
        CHECK(h.m.locked_tmds_hz == static_cast<uint64_t>(c.tmds_khz) * 1000u);
        CHECK(h.m.locked_clk_lane_hz == c.expected_clk_lane_hz);
    }
}

/* --- 3. Failure paths: no lock, lane not ready, bad rate while running -> PHY ends up off --- */
void test_failures_leave_phy_off() {
    { /* 3a. PLL never locks. */
        Harness h;
        h.m.inject_no_lock = true;
        CHECK(h.dev.start(148'500u) == Error::kPllLockTimeout);
        CHECK(!h.dev.locked() && h.m.is_fully_off() && h.m.violations == 0u);
        CHECK(h.m.now_us >= 5000u && h.m.now_us < 6000u);
    }
    { /* 3b. PLL locks, but lane never becomes ready (o_phy_rdy stays 0). */
        Harness h;
        h.m.inject_lane_not_ready = true;
        CHECK(h.dev.start(148'500u) == Error::kLaneReadyTimeout);
        CHECK(!h.dev.locked() && h.m.is_fully_off() && h.m.saw_apb_poweroff && h.m.violations == 0u);
        CHECK(h.m.now_us >= 5000u && h.m.now_us < 6000u);
    }
    { /* 3c. Unsupported rate while already running leaves PHY off. */
        Harness h;
        CHECK(h.dev.start(148'500u) == Error::kOk && h.dev.locked());
        CHECK(h.dev.start(27'000u) == Error::kNoValidPll);
        CHECK(!h.dev.locked() && h.m.is_fully_off() && h.m.violations == 0u);
    }
}

/* --- 4. Stop, idempotent stop, and second start (after stop, direct switch, after failure) --- */
void test_stop_and_second_start() {
    Harness h;
    CHECK(h.dev.start(148'500u) == Error::kOk && h.dev.locked());
    CHECK(h.m.locked_tmds_hz == 148'500'000u);

    /* Stop powers off cleanly via Table 27-10 APB sequence + GRF + resets + gates. */
    h.m.saw_apb_poweroff = false;
    h.dev.stop();
    CHECK(!h.dev.locked() && h.m.saw_apb_poweroff && h.m.is_fully_off() && h.m.violations == 0u);

    /* Second stop while already off must not touch APB while gated/in-reset. */
    h.dev.stop();
    CHECK(h.m.is_fully_off() && h.m.violations == 0u);

    /* Second start after stop at 74.25 MHz. */
    CHECK(h.dev.start(74'250u) == Error::kOk && h.dev.locked());
    CHECK(h.m.locked_tmds_hz == 74'250'000u && h.m.locked_clk_lane_hz == 74'250'000u && h.m.violations == 0u);

    /* Direct second start without explicit stop() -> switches to 594 MHz (1:40 clock lane). */
    h.m.saw_apb_poweroff = false;
    CHECK(h.dev.start(594'000u) == Error::kOk && h.m.saw_apb_poweroff && h.dev.locked());
    CHECK(h.m.locked_tmds_hz == 594'000'000u && h.m.locked_clk_lane_hz == 148'500'000u &&
          h.m.violations == 0u);

    /* Recovery after failed start. */
    h.m.inject_no_lock = true;
    CHECK(h.dev.start(148'500u) == Error::kPllLockTimeout && h.m.is_fully_off());
    h.m.inject_no_lock = false;
    CHECK(h.dev.start(297'000u) == Error::kOk && h.dev.locked());
    CHECK(h.m.locked_tmds_hz == 297'000'000u && h.m.violations == 0u);
}

/* --- 5. Order-of-steps negative tests: drop/reorder ONE step from HdptxPhy::start() and prove the model fails --- */
enum class OmitStep : uint8_t {
    kNone = 0,
    kBgrBias,
    kDelayAfterBgr,
    kInitRelease,
    kPllEn,
    kDelayAfterPllEn,
    kPcgPostdivWrite,
    kRopllAloneWrite,
    kMdivAfcWrite,
    kLaneEn,
    kClkLaneSel,
    kSer40Bit,
    kApbReleaseBeforeWrite,
    kEarlyLaneRelease,
    kSkipPostLockDelay,
};

struct FaultingPhy {
    Model &m;
    OmitStep omit;
    uint32_t read(uint32_t off) { return m.read_phy(off); }
    void write(uint32_t off, uint32_t v) {
        if (omit == OmitStep::kPcgPostdivWrite && off == kCmnReg0086) return;
        if (omit == OmitStep::kRopllAloneWrite && off == kCmnReg0099) return;
        if (omit == OmitStep::kMdivAfcWrite && off == kCmnReg0055) return;
        if (omit == OmitStep::kLaneEn && off == kIntopReg0207 && v != 0u) return;
        if (omit == OmitStep::kClkLaneSel && off == kLane3Reg061E) return;
        if (omit == OmitStep::kSer40Bit && off == kLaneBase + kLaneOffReg11) return;
        m.write_phy(off, v);
    }
    void delay_us(uint32_t us) {
        if (omit == OmitStep::kDelayAfterBgr && m.bgr_bias_on() && m.init_rst()) return;
        if (omit == OmitStep::kDelayAfterPllEn && m.pll_en_on() && m.cmn_rst()) return;
        if (omit == OmitStep::kSkipPostLockDelay && (m.grf_status0() & kGrfStatusPllLockDone) != 0u &&
            m.lane_rst())
            return;
        m.now_us += us;
    }
};

struct FaultingGrf {
    Model &m;
    OmitStep omit;
    uint32_t read(uint32_t off) { return m.read_grf(off); }
    void write(uint32_t off, uint32_t v) {
        if (omit == OmitStep::kBgrBias && off == kGrfCon0 && (v & (kGrfBiasEn | kGrfBgrEn)) != 0u) return;
        if (omit == OmitStep::kPllEn && off == kGrfCon0 && (v & kGrfPllEn) != 0u) return;
        m.write_grf(off, v);
    }
};

struct FaultingCru {
    Model &m;
    OmitStep omit;
    uint32_t read(uint32_t off) { return m.read_cru(off); }
    void write(uint32_t off, uint32_t v) {
        if (omit == OmitStep::kApbReleaseBeforeWrite && off == kCruSoftrstCon72 &&
            (v & (kCruRstPresetnHdptx0 << 16)) != 0u && (v & kCruRstPresetnHdptx0) == 0u)
            return;
        m.write_cru(off, v);
    }
};

struct FaultingPmu1 {
    Model &m;
    OmitStep omit;
    uint32_t read(uint32_t off) { return m.read_pmu1cru(off); }
    void write(uint32_t off, uint32_t v) {
        if (omit == OmitStep::kInitRelease && off == kPmu1CruSoftrstCon03 &&
            (v & (kPmu1CruRstInit << 16)) != 0u && (v & kPmu1CruRstInit) == 0u)
            return;
        if (omit == OmitStep::kEarlyLaneRelease && off == kPmu1CruSoftrstCon03 &&
            (v & (kPmu1CruRstCmn << 16)) != 0u && (v & kPmu1CruRstCmn) == 0u) {
            m.write_pmu1cru(off, hi16_masked(kPmu1CruRstCmn | kPmu1CruRstLane, 0u));
            return;
        }
        m.write_pmu1cru(off, v);
    }
};

Error run_with_omission(OmitStep omit, uint32_t &out_violations) {
    Model m;
    FaultingPhy phy{m, omit};
    FaultingGrf grf{m, omit};
    FaultingCru cru{m, omit};
    FaultingPmu1 pmu1{m, omit};
    HdptxPhy dev(phy, grf, cru, pmu1);
    const Error err = dev.start(148'500u);
    out_violations = m.violations;
    return err;
}

void test_model_catches_missing_steps() {
    uint32_t v = 0u;
    CHECK(run_with_omission(OmitStep::kNone, v) == Error::kOk && v == 0u);

    /* Missing PLL/CMN steps or premature lane release during cmn_rstn fail at PLL lock. */
    CHECK(run_with_omission(OmitStep::kBgrBias, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kDelayAfterBgr, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kInitRelease, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kPllEn, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kDelayAfterPllEn, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kPcgPostdivWrite, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kRopllAloneWrite, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kMdivAfcWrite, v) == Error::kPllLockTimeout);
    CHECK(run_with_omission(OmitStep::kApbReleaseBeforeWrite, v) == Error::kPllLockTimeout && v > 0u);
    CHECK(run_with_omission(OmitStep::kEarlyLaneRelease, v) == Error::kPllLockTimeout);

    /* Missing lane steps or skipped 10 us post-lock settle fail at lane ready. */
    CHECK(run_with_omission(OmitStep::kLaneEn, v) == Error::kLaneReadyTimeout);
    CHECK(run_with_omission(OmitStep::kClkLaneSel, v) == Error::kLaneReadyTimeout);
    CHECK(run_with_omission(OmitStep::kSer40Bit, v) == Error::kLaneReadyTimeout);
    CHECK(run_with_omission(OmitStep::kSkipPostLockDelay, v) == Error::kLaneReadyTimeout);

    /* Verify hi16 write-enable mask enforcement: writing without upper-16 mask is ignored. */
    Model m;
    GrfAcc grf{m};
    grf.write(kGrfCon0, kGrfBgrEn | kGrfBiasEn);
    CHECK(grf.read(kGrfCon0) == 0u);
}

} // namespace

int main() {
    test_pll_math_and_limits();
    test_start_rates();
    test_failures_leave_phy_off();
    test_stop_and_second_start();
    test_model_catches_missing_steps();

    if (g_failures != 0) {
        fprintf(stderr, "FAILED: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("ALL TESTS PASSED\n");
    return 0;
}
