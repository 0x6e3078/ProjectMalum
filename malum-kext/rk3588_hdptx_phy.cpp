/* Radxa ROCK 5B (RK3588) PMU, CRU, and Samsung HDPTXPHY0 148.5 MHz (1080p60) bring-up.
 *
 * Sequences and register tables derived from upstream Linux v6.14 (GPL-2.0):
 *   - drivers/pmdomain/rockchip/pm-domains.c
 *   - drivers/clk/rockchip/clk-rk3588.c & rst-rk3588.c
 *   - drivers/phy/rockchip/phy-rockchip-samsung-hdptx.c
 */

#include "rk3588_hdmi_proto.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_hdmi {
namespace {

struct RegVal {
    uint16_t off;
    uint8_t val;
};

inline constexpr uint16_t cmn_reg(uint16_t n) noexcept { return static_cast<uint16_t>(n * 4u); }
inline constexpr uint16_t sb_reg(uint16_t n) noexcept { return static_cast<uint16_t>(n * 4u); }
inline constexpr uint16_t lntop_reg(uint16_t n) noexcept { return static_cast<uint16_t>(n * 4u); }
inline constexpr uint16_t lane_reg(uint16_t n) noexcept { return static_cast<uint16_t>(n * 4u); }

/* Samsung HDPTXPHY common CMN init sequence (phy-rockchip-samsung-hdptx.c). */
constexpr RegVal kCommonCmnInit[] = {
    {cmn_reg(0x0009), 0x0c}, {cmn_reg(0x000a), 0x83}, {cmn_reg(0x000b), 0x06}, {cmn_reg(0x000c), 0x20},
    {cmn_reg(0x000d), 0xb8}, {cmn_reg(0x000e), 0x0f}, {cmn_reg(0x000f), 0x0f}, {cmn_reg(0x0010), 0x04},
    {cmn_reg(0x0011), 0x00}, {cmn_reg(0x0012), 0x26}, {cmn_reg(0x0013), 0x22}, {cmn_reg(0x0014), 0x24},
    {cmn_reg(0x0015), 0x77}, {cmn_reg(0x0016), 0x08}, {cmn_reg(0x0017), 0x00}, {cmn_reg(0x0018), 0x04},
    {cmn_reg(0x0019), 0x48}, {cmn_reg(0x001a), 0x01}, {cmn_reg(0x001b), 0x00}, {cmn_reg(0x001c), 0x01},
    {cmn_reg(0x001d), 0x64}, {cmn_reg(0x001f), 0x00}, {cmn_reg(0x0026), 0x53}, {cmn_reg(0x0029), 0x01},
    {cmn_reg(0x0030), 0x00}, {cmn_reg(0x0031), 0x20}, {cmn_reg(0x0032), 0x30}, {cmn_reg(0x0033), 0x0b},
    {cmn_reg(0x0034), 0x23}, {cmn_reg(0x0035), 0x00}, {cmn_reg(0x0038), 0x00}, {cmn_reg(0x0039), 0x00},
    {cmn_reg(0x003a), 0x00}, {cmn_reg(0x003b), 0x00}, {cmn_reg(0x003c), 0x80}, {cmn_reg(0x003e), 0x0c},
    {cmn_reg(0x003f), 0x83}, {cmn_reg(0x0040), 0x06}, {cmn_reg(0x0041), 0x20}, {cmn_reg(0x0042), 0xb8},
    {cmn_reg(0x0043), 0x00}, {cmn_reg(0x0044), 0x46}, {cmn_reg(0x0045), 0x24}, {cmn_reg(0x0046), 0xff},
    {cmn_reg(0x0047), 0x00}, {cmn_reg(0x0048), 0x44}, {cmn_reg(0x0049), 0xfa}, {cmn_reg(0x004a), 0x08},
    {cmn_reg(0x004b), 0x00}, {cmn_reg(0x004c), 0x01}, {cmn_reg(0x004d), 0x64}, {cmn_reg(0x004e), 0x14},
    {cmn_reg(0x004f), 0x00}, {cmn_reg(0x0050), 0x00}, {cmn_reg(0x005d), 0x0c}, {cmn_reg(0x005f), 0x01},
    {cmn_reg(0x006b), 0x04}, {cmn_reg(0x0073), 0x30}, {cmn_reg(0x0074), 0x00}, {cmn_reg(0x0075), 0x20},
    {cmn_reg(0x0076), 0x30}, {cmn_reg(0x0077), 0x08}, {cmn_reg(0x0078), 0x0c}, {cmn_reg(0x0079), 0x00},
    {cmn_reg(0x007b), 0x00}, {cmn_reg(0x007c), 0x00}, {cmn_reg(0x007d), 0x00}, {cmn_reg(0x007e), 0x00},
    {cmn_reg(0x007f), 0x00}, {cmn_reg(0x0080), 0x00}, {cmn_reg(0x0081), 0x09}, {cmn_reg(0x0082), 0x04},
    {cmn_reg(0x0083), 0x24}, {cmn_reg(0x0084), 0x20}, {cmn_reg(0x0085), 0x03}, {cmn_reg(0x0086), 0x01},
    {cmn_reg(0x0087), 0x0c}, {cmn_reg(0x008a), 0x55}, {cmn_reg(0x008b), 0x25}, {cmn_reg(0x008c), 0x2c},
    {cmn_reg(0x008d), 0x22}, {cmn_reg(0x008e), 0x14}, {cmn_reg(0x008f), 0x20}, {cmn_reg(0x0090), 0x00},
    {cmn_reg(0x0091), 0x00}, {cmn_reg(0x0092), 0x00}, {cmn_reg(0x0093), 0x00}, {cmn_reg(0x009a), 0x11},
    {cmn_reg(0x009b), 0x10},
};

constexpr RegVal kTmdsCmnInit[] = {
    {cmn_reg(0x0008), 0x00}, {cmn_reg(0x0011), 0x01}, {cmn_reg(0x0017), 0x20}, {cmn_reg(0x001e), 0x14},
    {cmn_reg(0x0020), 0x00}, {cmn_reg(0x0021), 0x00}, {cmn_reg(0x0022), 0x11}, {cmn_reg(0x0023), 0x00},
    {cmn_reg(0x0024), 0x00}, {cmn_reg(0x0025), 0x53}, {cmn_reg(0x0026), 0x00}, {cmn_reg(0x0027), 0x00},
    {cmn_reg(0x0028), 0x01}, {cmn_reg(0x002a), 0x00}, {cmn_reg(0x002b), 0x00}, {cmn_reg(0x002c), 0x00},
    {cmn_reg(0x002d), 0x00}, {cmn_reg(0x002e), 0x04}, {cmn_reg(0x002f), 0x00}, {cmn_reg(0x0030), 0x20},
    {cmn_reg(0x0031), 0x30}, {cmn_reg(0x0032), 0x0b}, {cmn_reg(0x0033), 0x23}, {cmn_reg(0x0034), 0x00},
    {cmn_reg(0x003d), 0x40}, {cmn_reg(0x0042), 0x78}, {cmn_reg(0x004e), 0x34}, {cmn_reg(0x005c), 0x25},
    {cmn_reg(0x005e), 0x4f}, {cmn_reg(0x0074), 0x04}, {cmn_reg(0x0081), 0x01}, {cmn_reg(0x0087), 0x04},
    {cmn_reg(0x0089), 0x00}, {cmn_reg(0x0095), 0x00}, {cmn_reg(0x0097), 0x02}, {cmn_reg(0x0099), 0x04},
    {cmn_reg(0x009b), 0x00},
};

constexpr RegVal kCommonSbInit[] = {
    {sb_reg(0x0114), 0x00}, {sb_reg(0x0115), 0x00}, {sb_reg(0x0116), 0x00}, {sb_reg(0x0117), 0x00},
};

/* TMDS low bitrate (< 340 MHz, 1/10 bitrate clock) LNTOP sequence. */
constexpr RegVal kTmdsLntopLowbr[] = {
    {lntop_reg(0x0201), 0x07}, {lntop_reg(0x0202), 0xc1}, {lntop_reg(0x0203), 0xf0},
    {lntop_reg(0x0204), 0x7c}, {lntop_reg(0x0205), 0x1f},
};

constexpr RegVal kLaneInitBase[] = {
    {0x03, 0x0c}, {0x07, 0x20}, {0x0a, 0x17}, {0x0b, 0x77}, {0x0c, 0x77}, {0x0d, 0x77}, {0x0e, 0x38},
    {0x10, 0x03}, {0x11, 0x0f}, {0x16, 0x02}, {0x1b, 0x01}, {0x1f, 0x15}, {0x20, 0xa0},
    /* TMDS lane overrides applied after common lane init. */
    {0x12, 0x00}, {0x1e, 0x00}, {0x03, 0x2f}, {0x05, 0x03}, {0x06, 0x1c},
};

template <size_t N> void write_seq(const MmioRegion &r, const RegVal (&seq)[N]) noexcept {
    for (size_t i = 0u; i < N; ++i) {
        r.wr32(seq[i].off, seq[i].val);
    }
}

void rmw32(const MmioRegion &r, uint32_t off, uint32_t mask, uint32_t val) noexcept {
    r.wr32(off, (r.rd32(off) & ~mask) | (val & mask));
}

bool power_on_pmu_domain(const MmioRegion &pmu, const PmuDomainSpec &pd, const char *name) noexcept {
    if ((pmu.rd32(kPmuRepairStOff) & pd.repair_st_mask) != 0u) {
        klog("[RK3588-HDMI] PMU %s already ON\n", name);
        return true;
    }

    const bool mem_was_on = (pmu.rd32(kPmuMemStOff) & pd.mem_st_mask) == 0u;
    pmu.wr32(kPmuPwrOff + pd.pwr_reg_off, hiword_update(0u, pd.pwr_mask));

    if (mem_was_on) {
        bool chain_ok = false;
        for (uint32_t i = 0u; i < 1000u; ++i) {
            if ((pmu.rd32(kPmuChainStOff) & pd.mem_st_mask) != 0u) {
                chain_ok = true;
                break;
            }
            udelay(10u);
        }
        if (!chain_ok) {
            klog("[RK3588-HDMI] PMU %s chain timeout\n", name);
            return false;
        }
        udelay(20u);
        pmu.wr32(kPmuMemPwrOff + pd.pwr_reg_off, hiword_update(pd.pwr_mask, pd.pwr_mask));
        for (uint32_t i = 0u; i < 1000u; ++i) {
            if ((pmu.rd32(kPmuMemStOff) & pd.mem_st_mask) != 0u) break;
            udelay(10u);
        }
        pmu.wr32(kPmuMemPwrOff + pd.pwr_reg_off, hiword_update(0u, pd.pwr_mask));
        for (uint32_t i = 0u; i < 1000u; ++i) {
            if ((pmu.rd32(kPmuMemStOff) & pd.mem_st_mask) == 0u) break;
            udelay(10u);
        }
    }

    bool pwr_ok = false;
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((pmu.rd32(kPmuRepairStOff) & pd.repair_st_mask) != 0u) {
            pwr_ok = true;
            break;
        }
        udelay(10u);
    }
    if (!pwr_ok) {
        klog("[RK3588-HDMI] PMU %s power-on timeout (repair=0x%08x)\n", name, pmu.rd32(kPmuRepairStOff));
        return false;
    }

    /* Release NIU bus idle request so AXI/APB transactions reach the powered domain. */
    pmu.wr32(kPmuReqOff + pd.req_reg_off, hiword_update(0u, pd.req_mask));
    bool idle_ok = false;
    for (uint32_t i = 0u; i < 1000u; ++i) {
        if ((pmu.rd32(kPmuAckOff) & pd.idle_mask) == 0u && (pmu.rd32(kPmuIdleOff) & pd.idle_mask) == 0u) {
            idle_ok = true;
            break;
        }
        udelay(10u);
    }
    if (!idle_ok) {
        klog("[RK3588-HDMI] PMU %s bus idle clear timeout (ack=0x%08x idle=0x%08x)\n", name,
             pmu.rd32(kPmuAckOff), pmu.rd32(kPmuIdleOff));
        return false;
    }
    klog("[RK3588-HDMI] PMU %s powered ON\n", name);
    return true;
}

void enable_display_clocks_and_resets(const MmioRegion &cru, const MmioRegion &pmu_cru) noexcept {
    /* Ungate (write 0) all VOP, VO1, HDCP1, HDMI0, and HDPTXPHY0 clocks in CRU/PMU1CRU. */
    cru.wr32(cru_clkgate(52u), hiword_update(0u, 0xE3FFu)); /* ACLK/HCLK/PCLK/DCLK_VOP0 + BIU + bridge0 */
    cru.wr32(cru_clkgate(53u), hiword_update(0u, 0x0508u)); /* PCLK_VOPGRF/CLK_VOP_PMU/ACLK_VOP_DOBY */
    cru.wr32(cru_clkgate(59u), hiword_update(0u, 0x127Fu)); /* VO1/HDCP1/VO1GRF roots & gates */
    cru.wr32(cru_clkgate(60u), hiword_update(0u, 0x88F0u)); /* H/A/PCLK_HDCP1, HDCP_KEY1, PCLK_HDMITX0, EARC */
    cru.wr32(cru_clkgate(61u), hiword_update(0u, 0x0001u)); /* CLK_HDMITX0_REF */
    cru.wr32(cru_clkgate(62u), hiword_update(0u, (1u << 6) | (1u << 8))); /* I2S5_8CH_TX src & mclk ("aud") */
    cru.wr32(cru_clkgate(72u), hiword_update(0u, 0x0020u)); /* PCLK_HDPTX0 */
    cru.wr32(cru_clkgate(73u), hiword_update(0u, 0x1000u)); /* CLK_HDMIHDP0 */
    cru.wr32(cru_clkgate(74u), hiword_update(0u, 0x0005u)); /* ACLK/HCLK_VO1USB_TOP_ROOT */
    pmu_cru.wr32(cru_clkgate(4u), hiword_update(0u, 1u << 7)); /* CLK_USB2PHY_HDPTXRXPHY_REF */

    /* Deassert (write 0) core resets for VOP2, VO1, HDCP1, HDMI0, LINKSYM0, and HDPTX0 top-level. */
    cru.wr32(cru_softrst(52u), hiword_update(0u, 0x63F0u)); /* VOP BIU/A/H/D0/bridge0 */
    cru.wr32(cru_softrst(53u), hiword_update(0u, 0x0308u)); /* VOPGRF/VOP_PMU/VOP_CHANNEL_BIU */
    cru.wr32(cru_softrst(59u), hiword_update(0u, 0x3F40u)); /* VO1 BIU/VO1GRF + SRST_A_HDCP1_BIU */
    cru.wr32(cru_softrst(60u), hiword_update(0u, (1u << 4) | (1u << 5) | (1u << 6) | (1u << 8) | (1u << 11)));
    cru.wr32(cru_softrst(61u), hiword_update(0u, 1u << 0));                  /* SRST_HDMITX0_REF */
    cru.wr32(cru_softrst(64u), hiword_update(0u, (1u << 12) | (1u << 14)));  /* SRST_LINKSYM_HDMITXPHY0 + BRIDGE0 */
    cru.wr32(cru_softrst(72u), hiword_update(0u, (1u << 5) | (1u << 12) | (1u << 13) | (1u << 14)));
    cru.wr32(cru_softrst(73u), hiword_update(0u, 1u << 12));                 /* SRST_HDMIHDP0 ("hdp") */
    cru.wr32(cru_softrst(74u), hiword_update(0u, (1u << 1) | (1u << 3)));
    udelay(20u);
}

} // namespace

bool init_power_clocks_and_phy_1080p60() noexcept {
    MmioRegion pmu{}, cru{}, pmu_cru{}, phy{}, phy_grf{};
    if (!pmu.map(kPmuPhys, 0x1000u) || !cru.map(kCruPhys, 0x1000u) || !pmu_cru.map(kPmuCruPhys, 0x1000u) ||
        !phy.map(kHdptx0PhyPhys, 0x2000u) || !phy_grf.map(kHdptx0GrfPhys, 0x1000u)) {
        klog("[RK3588-HDMI] failed to map PMU/CRU/HDPTXPHY0 MMIO\n");
        return false;
    }

    enable_display_clocks_and_resets(cru, pmu_cru);
    if (!power_on_pmu_domain(pmu, kPdVop, "PD_VOP") || !power_on_pmu_domain(pmu, kPdVo1, "PD_VO1")) {
        return false;
    }

    /* Samsung HDPTXPHY0 pre-power-up reset sequence (phy-rockchip-samsung-hdptx.c). */
    cru.wr32(cru_softrst(72u), hiword_update(1u << 5, 1u << 5)); /* assert SRST_P_HDPTX0 (APB) */
    udelay(25u);
    cru.wr32(cru_softrst(72u), hiword_update(0u, 1u << 5)); /* deassert APB */

    constexpr uint16_t kPhyRstInit = 1u << 11;
    constexpr uint16_t kPhyRstCmn = 1u << 12;
    constexpr uint16_t kPhyRstLane = 1u << 13;
    pmu_cru.wr32(cru_softrst(3u), hiword_update(kPhyRstInit | kPhyRstCmn | kPhyRstLane,
                                                kPhyRstInit | kPhyRstCmn | kPhyRstLane));
    phy_grf.wr32(kHdptxGrfCon0, hiword_update(0u, kHdptxIPllEn | kHdptxIBiasEn | kHdptxIBgrEn));

    /* Program common + TMDS CMN tables, then exact 148.5 MHz ROPLL parameters (ropll_tmds_cfg[6]). */
    write_seq(phy, kCommonCmnInit);
    write_seq(phy, kTmdsCmnInit);
    phy.wr32(cmn_reg(0x0051), 0x7Bu);          /* pms_mdiv = 123 */
    phy.wr32(cmn_reg(0x0055), 0x7Bu);          /* pms_mdiv_afc = 123 */
    phy.wr32(cmn_reg(0x0059), (1u << 4) | 1u); /* pms_pdiv=1, pms_refdiv=1 */
    phy.wr32(cmn_reg(0x005a), 3u << 4);        /* pms_sdiv = 3 (div 4) */
    rmw32(phy, cmn_reg(0x005e), 1u << 6, 1u << 6); /* sdm_en = 1 */
    rmw32(phy, cmn_reg(0x0064), 1u << 3, 0u);      /* sdm_num_sign = 0 */
    phy.wr32(cmn_reg(0x0060), 4u);             /* sdm_deno = 4 */
    phy.wr32(cmn_reg(0x0065), 3u);             /* sdm_num = 3 */
    rmw32(phy, cmn_reg(0x0069), 0x7u, 5u);     /* sdc_n = 5 */
    phy.wr32(cmn_reg(0x006c), 5u);             /* sdc_num = 5 */
    phy.wr32(cmn_reg(0x0070), 0x10u);          /* sdc_deno = 0x10 */
    rmw32(phy, cmn_reg(0x0086), 0xF1u, (3u << 4) | 1u); /* PCG postdiv=3 + pixel clk enable */

    /* Post-enable PLL: BGR/BIAS -> deassert INIT -> PLL_EN -> deassert CMN -> wait PHY_CLK_RDY. */
    phy_grf.wr32(kHdptxGrfCon0, hiword_update(kHdptxIBiasEn | kHdptxIBgrEn, kHdptxIBiasEn | kHdptxIBgrEn));
    udelay(15u);
    pmu_cru.wr32(cru_softrst(3u), hiword_update(0u, kPhyRstInit));
    udelay(15u);
    phy_grf.wr32(kHdptxGrfCon0, hiword_update(kHdptxIPllEn, kHdptxIPllEn));
    udelay(15u);
    pmu_cru.wr32(cru_softrst(3u), hiword_update(0u, kPhyRstCmn));

    bool clk_rdy = false;
    for (uint32_t i = 0u; i < 100u; ++i) {
        if ((phy_grf.rd32(kHdptxGrfStatus) & kHdptxOPhyClkRdy) != 0u) {
            clk_rdy = true;
            break;
        }
        udelay(20u);
    }
    if (!clk_rdy) {
        klog("[RK3588-HDMI] HDPTXPHY0 PHY_CLK_RDY timeout (status=0x%08x)\n",
             phy_grf.rd32(kHdptxGrfStatus));
        return false;
    }

    /* Configure SB, LNTOP (1/10 low-bitrate TMDS), and all 4 lanes (0x0300..0x0600). */
    write_seq(phy, kCommonSbInit);
    phy.wr32(lntop_reg(0x0200), 0x06u);
    write_seq(phy, kTmdsLntopLowbr);
    phy.wr32(lntop_reg(0x0206), 0x07u);
    phy.wr32(lntop_reg(0x0207), 0x0Fu);
    for (uint16_t bank = 0x0300u; bank <= 0x0600u; bank += 0x0100u) {
        for (size_t i = 0u; i < sizeof(kLaneInitBase) / sizeof(kLaneInitBase[0]); ++i) {
            uint8_t v = kLaneInitBase[i].val;
            if (bank == 0x0600u && kLaneInitBase[i].off == 0x1Eu) v = 0x08u; /* lane 3 clock */
            phy.wr32(lane_reg(static_cast<uint16_t>(bank + kLaneInitBase[i].off)), v);
        }
    }

    /* Deassert LANE reset and wait for PHY_RDY + PLL_LOCK_DONE. */
    pmu_cru.wr32(cru_softrst(3u), hiword_update(0u, kPhyRstLane));
    phy_grf.wr32(kHdptxGrfCon0, hiword_update(kHdptxIBiasEn | kHdptxIBgrEn, kHdptxIBiasEn | kHdptxIBgrEn));
    bool lane_ok = false;
    for (uint32_t i = 0u; i < 100u; ++i) {
        const uint32_t st = phy_grf.rd32(kHdptxGrfStatus);
        if ((st & (kHdptxOPhyRdy | kHdptxOPllLockDone)) == (kHdptxOPhyRdy | kHdptxOPllLockDone)) {
            lane_ok = true;
            break;
        }
        udelay(100u);
    }
    if (!lane_ok) {
        klog("[RK3588-HDMI] HDPTXPHY0 lane lock timeout (status=0x%08x)\n", phy_grf.rd32(kHdptxGrfStatus));
        return false;
    }

    /* Route DCLK_VOP0 (CRU CLKSEL_CON(112) bits [8:7] = 1) directly from clk_hdmiphy_pixel0 (148.5 MHz). */
    cru.wr32(cru_clksel(112u), hiword_update(1u << 7, 3u << 7));
    cru.wr32(cru_clkgate(52u), hiword_update(0u, 1u << 13));
    klog("[RK3588-HDMI] HDPTXPHY0 locked @ 148.5 MHz TMDS (status=0x%08x, DCLK_VOP0=hdmiphy0)\n",
         phy_grf.rd32(kHdptxGrfStatus));
    return true;
}

} // namespace ravyn::rk3588_hdmi
