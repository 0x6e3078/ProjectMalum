#include "hdmi_kms_bcm2712.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::hdmi_kms {
namespace {

/* BCM2712 VC6 physical register banks (bcm2712.dtsi) */
struct PortAddrs {
    uint64_t hdmi;
    uint64_t dvp_port;
    uint64_t phy;
    uint64_t rm;
    uint64_t packet;
    uint64_t csc;
    uint64_t pv;
    uint32_t hd_vid_ctl_off;
    uint32_t dvp_reset_bit;
};

constexpr PortAddrs kPortAddrs[2] = {
    {0x107c701400ULL, 0x107c701000ULL, 0x107c701d00ULL, 0x107c702000ULL, 0x107c703800ULL, 0x107c700100ULL,
     0x107c410000ULL, 0x044u, 1u},
    {0x107c706400ULL, 0x107c706000ULL, 0x107c706d00ULL, 0x107c707000ULL, 0x107c708800ULL, 0x107c700180ULL,
     0x107c411000ULL, 0x048u, 2u},
};

constexpr uint64_t kHdBase = 0x107c720000ULL;
constexpr uint64_t kDvpClkBase = 0x107c700000ULL;
constexpr uint64_t kHvsBase = 0x107c580000ULL;
constexpr uint32_t kHvsSize = 0x1a000u;
constexpr uint32_t kHvsDlist = 0x4000u;

/* Shared HD registers (0x107c720000) */
constexpr uint32_t kHdDvpCtl = 0x000u;
constexpr uint32_t kHdVidCtlEnable = 1u << 31;
constexpr uint32_t kHdVidCtlUnderflowEn = 1u << 30;
constexpr uint32_t kHdVidCtlFrameCntRst = 1u << 29;
constexpr uint32_t kHdVidCtlVsyncLow = 1u << 28;
constexpr uint32_t kHdVidCtlHsyncLow = 1u << 27;
constexpr uint32_t kHdVidCtlClrRgb = 1u << 23;
constexpr uint32_t kHdVidCtlBlankPix = 1u << 18;
constexpr uint32_t kHdVidCtlBlankInsEn = 1u << 16;

/* DVP clock/reset controller (0x107c700000) */
constexpr uint32_t kDvpSwInit = 0x04u;

/* Per-port DVP registers (0x107c701000 / 0x107c706000) */
constexpr uint32_t kDvpClockStop = 0x0bcu;
constexpr uint32_t kDvpVecIfCfg = 0x0f0u;
constexpr uint32_t kDvpVecIfXbar = 0x0f4u;
constexpr uint32_t kDvpClockStopPixel = 1u << 1;

/* Per-port HDMI core registers (vc6_hdmi_hdmi0/1_fields) */
constexpr uint32_t kHdmiFifoCtl = 0x07cu;
constexpr uint32_t kHdmiRamPacketConfig = 0x0c4u;
constexpr uint32_t kHdmiRamPacketStatus = 0x0ccu;
constexpr uint32_t kHdmiSchedulerCtl = 0x0e8u;
constexpr uint32_t kHdmiHorza = 0x0ecu;
constexpr uint32_t kHdmiHorzb = 0x0f0u;
constexpr uint32_t kHdmiVerta0 = 0x0f4u;
constexpr uint32_t kHdmiVertb0 = 0x0f8u;
constexpr uint32_t kHdmiVerta1 = 0x100u;
constexpr uint32_t kHdmiVertb1 = 0x104u;
constexpr uint32_t kHdmiMiscCtl = 0x114u;
constexpr uint32_t kHdmiDeepColorCfg1 = 0x18cu;
constexpr uint32_t kHdmiGcpConfig = 0x194u;
constexpr uint32_t kHdmiGcpWord1 = 0x198u;
constexpr uint32_t kHdmiScramblerCtl = 0x1e4u;

constexpr uint32_t kFifoRecenterDone = 1u << 14;
constexpr uint32_t kFifoRecenter = 1u << 6;
constexpr uint32_t kFifoMasterSlaveN = 1u << 0;
constexpr uint32_t kFifoValidWriteMask = 0xefffu;
constexpr uint32_t kRamPacketEnable = 1u << 16;
constexpr uint32_t kSchedManualFormat = 1u << 15;
constexpr uint32_t kSchedIgnoreVsyncPred = 1u << 5;
constexpr uint32_t kSchedHdmiActive = 1u << 1;
constexpr uint32_t kSchedModeHdmi = 1u << 0;

/* Per-port VC6 HDMI PHY registers (0x107c701d00 / 0x107c706d00) */
constexpr uint32_t kPhyResetCtl = 0x000u;
constexpr uint32_t kPhyPowerupCtl = 0x004u;
constexpr uint32_t kPhyCtl0 = 0x008u;
constexpr uint32_t kPhyCtl1 = 0x00cu;
constexpr uint32_t kPhyCtl2 = 0x010u;
constexpr uint32_t kPhyCtlCk = 0x014u;
constexpr uint32_t kPhyPllRefclk = 0x01cu;
constexpr uint32_t kPhyPllPostKdiv = 0x028u;
constexpr uint32_t kPhyPllVcoclkDiv = 0x02cu;
constexpr uint32_t kPhyPllCfg = 0x044u;
constexpr uint32_t kPhyTmdsWordSel = 0x054u;
constexpr uint32_t kPhyPllMisc0 = 0x060u;
constexpr uint32_t kPhyPllResetCtl = 0x190u;
constexpr uint32_t kPhyPllPowerupCtl = 0x194u;

/* Per-port Rate Manager registers (0x107c702000 / 0x107c707000) */
constexpr uint32_t kRmOffset = 0x018u;

/* Per-port CSC registers (0x107c700100 / 0x107c700180) */
constexpr uint32_t kCscCtl = 0x000u;
constexpr uint32_t kCsc12_11 = 0x004u;
constexpr uint32_t kCsc14_13 = 0x008u;
constexpr uint32_t kCsc22_21 = 0x00cu;
constexpr uint32_t kCsc24_23 = 0x010u;
constexpr uint32_t kCsc32_31 = 0x014u;
constexpr uint32_t kCsc34_33 = 0x018u;
constexpr uint32_t kCscChanCtl = 0x02cu;

/* PixelValve registers (0x107c410000 / 0x107c411000) */
constexpr uint32_t kPvControl = 0x00u;
constexpr uint32_t kPvVControl = 0x04u;
constexpr uint32_t kPvVsyncdEven = 0x08u;
constexpr uint32_t kPvHorza = 0x0cu;
constexpr uint32_t kPvHorzb = 0x10u;
constexpr uint32_t kPvVerta = 0x14u;
constexpr uint32_t kPvVertb = 0x18u;
constexpr uint32_t kPvMuxCfg = 0x34u;
constexpr uint32_t kPvPipeInitCtrl = 0x94u;

constexpr uint32_t kPvControlEn = 1u << 0;
constexpr uint32_t kPvControlFifoClr = 1u << 1;
constexpr uint32_t kPvControlWaitHstart = 1u << 12;
constexpr uint32_t kPvControlTriggerUnderflow = 1u << 13;
constexpr uint32_t kPvControlClrAtStart = 1u << 14;
constexpr uint32_t kPvVControlViden = 1u << 0;
constexpr uint32_t kPvVControlContinuous = 1u << 1;
constexpr uint32_t kPvVControlOddTiming = 1u << 29;

struct PortMaps {
    bool mapped;
    bool scdc_active;
    MmioRegion hdmi, dvp_port, phy, rm, packet, csc, pv;
};

PortMaps g_ports[2]{};
uint32_t g_port_pclk_hz[2]{0u, 0u};
MmioRegion g_hd{};
MmioRegion g_dvp_clk{};
MmioRegion g_hvs{};
uint32_t g_hvs_id = 0u;
bool g_hvs_cob_set = false;

inline uint32_t hvs_disp_base(bool d0, uint32_t ch) noexcept {
    return d0 ? (0x100u + ch * 0x40u) : (0x30u + ch * 0x20u);
}
inline uint32_t hvs_ctrl0_off(bool d0, uint32_t ch) noexcept {
    return hvs_disp_base(d0, ch) + 0x00u;
}
inline uint32_t hvs_ctrl1_off(bool d0, uint32_t ch) noexcept {
    return hvs_disp_base(d0, ch) + 0x04u;
}
inline uint32_t hvs_lptrs_off(bool d0, uint32_t ch) noexcept {
    return hvs_disp_base(d0, ch) + (d0 ? 0x10u : 0x0cu);
}
inline uint32_t hvs_cob_off(bool d0, uint32_t ch) noexcept {
    return hvs_disp_base(d0, ch) + (d0 ? 0x14u : 0x10u);
}

bool ensure_shared_maps() noexcept {
    if (!g_hvs.valid() && !g_hvs.map(kHvsBase, kHvsSize)) return false;
    if (!g_hvs_id) g_hvs_id = g_hvs.rd32(0x00u) & 0xFFu;
    if (g_hvs_id != 0x53u && g_hvs_id != 0x54u) return false;
    if (!g_hd.valid() && !g_hd.map(kHdBase, 0x100u)) return false;
    if (!g_dvp_clk.valid() && !g_dvp_clk.map(kDvpClkBase, 0x10u)) return false;
    return true;
}

bool ensure_port_maps(uint32_t port) noexcept {
    if (port >= 2u || !ensure_shared_maps()) return false;
    auto &pm = g_ports[port];
    if (pm.mapped) return true;
    const auto &a = kPortAddrs[port];
    if (!pm.hdmi.map(a.hdmi, 0x300u)) return false;
    if (!pm.dvp_port.map(a.dvp_port, 0x200u)) return false;
    if (!pm.phy.map(a.phy, 0x300u)) return false;
    if (!pm.rm.map(a.rm, 0x80u)) return false;
    if (!pm.packet.map(a.packet, 0x200u)) return false;
    if (!pm.csc.map(a.csc, 0x80u)) return false;
    if (!pm.pv.map(a.pv, 0x100u)) return false;
    pm.mapped = true;
    return true;
}

bool poll_reg_eq(const MmioRegion &r, uint32_t off, uint32_t mask, uint32_t want, uint32_t max_ms) noexcept {
    for (uint32_t i = 0u; i <= max_ms; ++i) {
        if ((r.rd32(off) & mask) == want) return true;
        if (i < max_ms) kpi_IOSleep(1u);
    }
    return false;
}

/* Exact upstream vc6_phy_get_vco_freq() + phy_get_rm_offset() (54 MHz oscillator). */
uint64_t vc6_vco_freq(uint64_t tmds_hz, uint32_t &out_div) noexcept {
    constexpr uint64_t kVcoMin = 8000000000ULL;
    constexpr uint64_t kVcoMax = 12000000000ULL;
    uint32_t div = 1u;
    while (tmds_hz * div * 10ULL < kVcoMin)
        ++div;
    const uint32_t min_div = div;
    while (tmds_hz * (div + 1u) * 10ULL < kVcoMax)
        ++div;
    const uint32_t max_div = div;
    div = min_div + (max_div - min_div) / 2u;
    out_div = div;
    return tmds_hz * div * 10ULL;
}

uint32_t vc6_rm_offset(uint64_t vco_hz) noexcept {
    /* 9.22 fixed point: ((vco_hz * 2) << 22) / 54,000,000 >> 2.
     * Max numerator = 12e9 * 2 * 2^22 = 1.0066e17 < UINT64_MAX (1.844e19). */
    const uint64_t num = (vco_hz * 2ULL) << 22;
    return static_cast<uint32_t>((num / 54000000ULL) >> 2);
}

void vc6_phy_reset(PortMaps &pm) noexcept {
    pm.phy.wr32(kPhyResetCtl, 0u);
    pm.phy.wr32(kPhyPowerupCtl, 0u);
    pm.phy.wr32(kPhyPllPostKdiv, 1u << 4 /* BYPASS_EN */);
}

void vc6_phy_init(PortMaps &pm, uint32_t pclk_hz, uint32_t &out_vco_div, uint32_t &out_rm) noexcept {
    const uint64_t vco_hz = vc6_vco_freq(pclk_hz, out_vco_div);
    out_rm = vc6_rm_offset(vco_hz);

    vc6_phy_reset(pm);

    static constexpr uint32_t kPllMisc[9] = {
        0x810c6000u, 0x00b8c451u, 0x46402e31u, 0x00b8c005u, 0x42410261u,
        0xcc021001u, 0xc8301c80u, 0xb0804444u, 0xf80f8000u,
    };
    for (uint32_t i = 0u; i < 9u; ++i) {
        pm.phy.wr32(kPhyPllMisc0 + i * 4u, kPllMisc[i]);
    }

    pm.phy.wr32(kPhyPllRefclk, (1u << 13 /* CMOS */) | 54u);
    pm.phy.wr32(kPhyResetCtl, 0x7fu);
    pm.rm.wr32(kRmOffset, (1u << 31 /* OFFSET_ONLY */) | (out_rm & 0x7FFFFFFFu));
    pm.phy.wr32(kPhyPllVcoclkDiv, (1u << 10 /* VCODIV_EN */) | (out_vco_div & 0x3FFu));
    pm.phy.wr32(kPhyPllCfg, 0u);
    pm.phy.wr32(kPhyPllPostKdiv, (2u << 2 /* CLK0_SEL */) | 1u /* KDIV */);

    /* Exact vc6_hdmi_phy_settings 3-band lane drive/termination values */
    uint32_t data_ctl = 0x80828700u;
    uint32_t clk_ctl = 0x80828700u;
    if (pclk_hz > 297000000u) {
        data_ctl = 0x848F8700u;
        clk_ctl = 0x849F8F00u;
    } else if (pclk_hz > 222000000u) {
        data_ctl = 0xC0870000u;
        clk_ctl = 0xC0870800u;
    }
    pm.phy.wr32(kPhyCtl0, data_ctl);
    pm.phy.wr32(kPhyCtl1, data_ctl);
    pm.phy.wr32(kPhyCtl2, data_ctl);
    pm.phy.wr32(kPhyCtlCk, clk_ctl);

    pm.phy.wr32(kPhyTmdsWordSel, (pclk_hz >= 340000000u) ? 3u : 0u);

    /* BG | LDO | BIAS | TX_CK | TX_2 | TX_1 | TX_0 */
    pm.phy.wr32(kPhyPowerupCtl, 0x1CFu);
    pm.phy.wr32(kPhyPllPowerupCtl, 1u);

    const uint32_t rst = pm.phy.rd32(kPhyPllResetCtl);
    pm.phy.wr32(kPhyPllResetCtl, rst & ~1u);
    udelay(10u);
    pm.phy.wr32(kPhyPllResetCtl, rst | 1u);
    kpi_IOSleep(2u);
}

void write_avi_infoframe(PortMaps &pm, uint8_t vic, uint32_t w, uint32_t h) noexcept {
    constexpr uint32_t kSlot = 2u; /* HDMI_INFOFRAME_TYPE_AVI (0x82) - 0x80 */
    constexpr uint32_t kBit = 1u << kSlot;
    constexpr uint32_t kOff = kSlot * 0x24u;

    pm.hdmi.wr32(kHdmiRamPacketConfig, pm.hdmi.rd32(kHdmiRamPacketConfig) & ~kBit);
    (void)poll_reg_eq(pm.hdmi, kHdmiRamPacketStatus, kBit, 0u, 50u);

    uint8_t buf[21];
    mem_zero(buf, sizeof(buf));
    buf[0] = 0x82u; /* AVI InfoFrame */
    buf[1] = 0x02u; /* Version 2 */
    buf[2] = 0x0Du; /* Length 13 */
    buf[4] = 0x00u; /* RGB, no scan/bar/active-format info */
    /* Picture aspect ratio in PB2[5:4]: 1=4:3, 2=16:9, 0=none; active format = 0x08 (same) */
    uint8_t pic_ar = 0u;
    if (w * 3u == h * 4u)
        pic_ar = 0x10u;
    else if (w * 9u == h * 16u)
        pic_ar = 0x20u;
    buf[5] = static_cast<uint8_t>(pic_ar | 0x08u);
    buf[6] = 0x08u; /* Q1:Q0 = 2 (Full Range RGB 0..255) */
    buf[7] = (vic <= 127u) ? vic : 0u;

    uint32_t sum = 0u;
    for (uint32_t i = 0u; i < 17u; ++i)
        sum += buf[i];
    buf[3] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);

    /* Pack 7 bytes per 2 words (exact vc4_hdmi_write_infoframe layout) */
    uint32_t reg = kOff;
    for (uint32_t i = 0u; i < 17u; i += 7u) {
        const uint32_t w0 = static_cast<uint32_t>(buf[i + 0u]) | (static_cast<uint32_t>(buf[i + 1u]) << 8) |
                            (static_cast<uint32_t>(buf[i + 2u]) << 16);
        const uint32_t w1 = static_cast<uint32_t>(buf[i + 3u]) | (static_cast<uint32_t>(buf[i + 4u]) << 8) |
                            (static_cast<uint32_t>(buf[i + 5u]) << 16) |
                            (static_cast<uint32_t>(buf[i + 6u]) << 24);
        pm.packet.wr32(reg, w0);
        reg += 4u;
        pm.packet.wr32(reg, w1);
        reg += 4u;
    }
    while (reg < kOff + 0x24u) {
        pm.packet.wr32(reg, 0u);
        reg += 4u;
    }
    pm.hdmi.wr32(kHdmiRamPacketConfig, pm.hdmi.rd32(kHdmiRamPacketConfig) | kBit);
    (void)poll_reg_eq(pm.hdmi, kHdmiRamPacketStatus, kBit, kBit, 50u);
}

void recenter_hdmi_fifo(PortMaps &pm) noexcept {
    const uint32_t drift = pm.hdmi.rd32(kHdmiFifoCtl) & kFifoValidWriteMask;
    pm.hdmi.wr32(kHdmiFifoCtl, drift & ~kFifoRecenter);
    pm.hdmi.wr32(kHdmiFifoCtl, drift | kFifoRecenter);
    kpi_IOSleep(2u);
    pm.hdmi.wr32(kHdmiFifoCtl, drift & ~kFifoRecenter);
    pm.hdmi.wr32(kHdmiFifoCtl, drift | kFifoRecenter);
    (void)poll_reg_eq(pm.hdmi, kHdmiFifoCtl, kFifoRecenterDone, kFifoRecenterDone, 10u);
}

void setup_hvs_cob_once(bool d0) noexcept {
    if (g_hvs_cob_set) return;
    if ((g_hvs.rd32(0x20u) & (1u << 31)) == 0u) {
        g_hvs.wr32(0x20u, (1u << 31) | (8u << 18) | (15u << 4));
    }
    /* Set HVS arbiter priority to max (vc6_hvs_hw_init: PRI_MAP0/1 = 0x38/0x3c on D0, 0xb8/0xbc on C0). */
    g_hvs.wr32(d0 ? 0x38u : 0xb8u, 0xffffffffu);
    g_hvs.wr32(d0 ? 0x3cu : 0xbcu, 0xffffffffu);
    /* Upstream VC6 4K COB allocation (vc4_hvs.c): ch2=0..3840, ch1=3856..19200, ch0=19216..34560 */
    g_hvs.wr32(hvs_cob_off(d0, 2u), (3840u << 16) | 0u);
    g_hvs.wr32(hvs_cob_off(d0, 1u), (19200u << 16) | 3856u);
    g_hvs.wr32(hvs_cob_off(d0, 0u), (34560u << 16) | 19216u);
    g_hvs_cob_set = true;
}

bool write_scdc_reliable(uint32_t port, uint8_t val) noexcept {
    for (uint32_t attempt = 0u; attempt < 5u; ++attempt) {
        if (mbox::scdc_write(port, 0x20u, val)) return true;
        kpi_IOSleep(20u);
    }
    return false;
}

} // namespace

bool is_supported() noexcept {
    uint32_t kms_arg = 1u;
    (void)kpi_PE_parse_boot_argn("pi5_kms", &kms_arg, sizeof(kms_arg));
    if (kms_arg == 0u) return false;
    return ensure_shared_maps();
}

void disable_port(uint32_t port) noexcept {
    if (!is_supported() || port >= 2u || !ensure_port_maps(port)) return;
    auto &pm = g_ports[port];
    const auto &addr = kPortAddrs[port];
    const bool d0 = (g_hvs_id == 0x54u);
    const uint32_t ch = port;

    /* Clean CRTC / Encoder / HVS disable (exact upstream BCM2712 sequence) */
    pm.pv.wr32(kPvVControl, pm.pv.rd32(kPvVControl) & ~kPvVControlViden);
    (void)poll_reg_eq(pm.pv, kPvVControl, kPvVControlViden, 0u, 5u);
    kpi_IOSleep(20u); /* BCM2711/2712 PV-to-HDMI FIFO drain delay */

    pm.hdmi.wr32(kHdmiRamPacketConfig, kRamPacketEnable);
    /* BCM2712 erratum: set CLRRGB | BLANKPIX, NEVER clear VC4_HD_VID_CTL_ENABLE (locks SoC). */
    g_hd.wr32(addr.hd_vid_ctl_off, g_hd.rd32(addr.hd_vid_ctl_off) | kHdVidCtlClrRgb | kHdVidCtlBlankPix);
    kpi_IOSleep(2u);

    pm.pv.wr32(kPvControl, pm.pv.rd32(kPvControl) & ~kPvControlEn);
    pm.pv.wr32(kPvControl, pm.pv.rd32(kPvControl) | kPvControlFifoClr);

    const uint32_t ctrl0_off = hvs_ctrl0_off(d0, ch);
    if (g_hvs.rd32(ctrl0_off) & (1u << 31)) {
        g_hvs.wr32(ctrl0_off, g_hvs.rd32(ctrl0_off) | (1u << 30 /* RESET */));
        g_hvs.wr32(ctrl0_off, g_hvs.rd32(ctrl0_off) & ~(1u << 31 /* ENB */));
    }

    vc6_phy_reset(pm);
    pm.hdmi.wr32(kHdmiScramblerCtl, pm.hdmi.rd32(kHdmiScramblerCtl) & ~1u);
    if (pm.scdc_active) {
        (void)mbox::scdc_write(port, 0x20u, 0x00u);
        pm.scdc_active = false;
    }
    g_port_pclk_hz[port] = 0u;
}

bool set_mode(uint32_t port, const mbox::EdidTiming &timing, uint64_t fb_pa, uint32_t fb_stride,
              uint32_t dlist_slot, bool is_hdmi, bool scdc_supported, ModeSetResult &out) noexcept {
    mem_zero(&out, sizeof(out));
    if (!is_supported() || port >= 2u || !ensure_port_maps(port)) return false;
    if (timing.width < 640u || timing.width > 4096u || timing.height < 480u || timing.height > 2160u ||
        timing.pclk_hz < 25000000u || timing.pclk_hz > 600000000u ||
        timing.h_blank <= (timing.h_fp + timing.h_sw) || timing.v_blank <= (timing.v_fp + timing.v_sw) ||
        timing.h_sw == 0u || timing.v_sw == 0u || fb_pa == 0ULL || fb_stride < timing.width * 4u) {
        return false;
    }

    auto &pm = g_ports[port];
    const auto &addr = kPortAddrs[port];
    const bool d0 = (g_hvs_id == 0x54u);
    const uint32_t ch = port; /* BCM2712: HDMI0 -> PV0 -> HVS ch0, HDMI1 -> PV1 -> HVS ch1 */
    const uint32_t h_bp = timing.h_blank - timing.h_fp - timing.h_sw;
    const uint32_t v_bp = timing.v_blank - timing.v_fp - timing.v_sw;
    const bool hpos = (timing.flags & mbox::kEdidFlagHPos) != 0u;
    const bool vpos = (timing.flags & mbox::kEdidFlagVPos) != 0u;
    const bool need_scdc = (timing.pclk_hz > 340000000u) && scdc_supported;

    /* 1. Clean CRTC / Encoder / HVS disable (exact upstream BCM2712 sequence) */
    disable_port(port);
    const uint32_t ctrl0_off = hvs_ctrl0_off(d0, ch);

    /* 2. Configure shared firmware clocks (HSM, Pixel BVB, Disp) using max active port clock */
    g_port_pclk_hz[port] = timing.pclk_hz;
    const uint32_t max_pclk = (g_port_pclk_hz[0] > g_port_pclk_hz[1]) ? g_port_pclk_hz[0] : g_port_pclk_hz[1];
    uint32_t hsm_hz = static_cast<uint32_t>((static_cast<uint64_t>(max_pclk) * 101ULL) / 100ULL);
    if (hsm_hz < 120000000u) hsm_hz = 120000000u;
    uint32_t hsm_max = 0u;
    if (mbox::get_max_clock_rate(mbox::kClkM2mc, &hsm_max) && hsm_max > 0u && hsm_hz > hsm_max) {
        hsm_hz = hsm_max;
    }
    (void)mbox::set_clock_rate(mbox::kClkM2mc, hsm_hz, 0u);
    (void)mbox::set_clock_state(mbox::kClkM2mc, 1u);

    const uint32_t bvb_hz = (max_pclk > 297000000u)   ? 300000000u
                            : (max_pclk > 148500000u) ? 150000000u
                                                      : 75000000u;
    (void)mbox::set_clock_rate(mbox::kClkPixelBvb, bvb_hz, 0u);
    (void)mbox::set_clock_state(mbox::kClkPixelBvb, 1u);

    uint32_t disp_max = 0u;
    if (mbox::get_max_clock_rate(mbox::kClkDisp, &disp_max) && disp_max >= 500000000u) {
        (void)mbox::set_clock_rate(mbox::kClkDisp, disp_max, 0u);
    }
    (void)mbox::set_clock_state(mbox::kClkDisp, 1u);

    /* Ensure DVP 108 MHz gate is enabled (CLK_GATE_SET_TO_DISABLE: bit 3=HDMI0, bit 4=HDMI1)
     * and pulse DVP reset for this HDMI port (vc5_hdmi_reset). */
    g_dvp_clk.wr32(0x08u, g_dvp_clk.rd32(0x08u) & ~(1u << (3u + port)));
    const uint32_t rst_mask = 1u << addr.dvp_reset_bit;
    const uint32_t sw_init = g_dvp_clk.rd32(kDvpSwInit);
    g_dvp_clk.wr32(kDvpSwInit, sw_init | rst_mask);
    udelay(10u);
    g_dvp_clk.wr32(kDvpSwInit, sw_init & ~rst_mask);
    udelay(10u);
    g_hd.wr32(kHdDvpCtl, 0u);
    pm.dvp_port.wr32(kDvpClockStop, pm.dvp_port.rd32(kDvpClockStop) | kDvpClockStopPixel);

    /* 3. HVS6 COB + Primary Plane Display List + Channel Enable
     * BCM2712 D0 (VC4_GEN_6_D, HVS id=0x54) moves fixed-alpha mode out of CTL2[31:30] into
     * CTL0[19:18] (SCALER6D_CTL0_ALPHA_MASK_FIXED = 3 << 18 = 0x000c0000) and requires CTL2[31:30] = 0. */
    setup_hvs_cob_once(d0);
    const uint32_t w0 =
        d0 ? 0x490cc007u
           : 0x4900c007u;   /* VALID | NEXT=9 | [D0 FIXED_ALPHA] | UNITY | ORDERRGBA=2 | RGBA8888 */
    const uint32_t w1 = 0u; /* x=0, y=0 */
    const uint32_t w2 =
        d0 ? 0x0000fff0u : 0x4000fff0u; /* D0: ALPHA=0xfff; C0: ALPHA_MODE_FIXED(1<<30) | ALPHA=0xfff */
    const uint32_t w3 = ((timing.height - 1u) << 16) | (timing.width - 1u);
    const uint32_t w4 = 0xc0c0c0c0u;
    /* Disjoint HVS6 UPM prefetch windows per HDMI port (port 0: base=0 handle=1; port 1: base=256 handle=2). */
    const uint32_t upm_base = (port == 0u) ? 0u : 256u;
    const uint32_t upm_handle = port + 1u;
    const uint32_t w5 = (upm_base << 16) | (upm_handle << 10) | static_cast<uint32_t>((fb_pa >> 32) & 0xFFu);
    const uint32_t w6 = static_cast<uint32_t>(fb_pa & 0xFFFFFFFFu);
    const uint32_t w7 = fb_stride & 0x1FFFFu;
    out.hvs_primary[0] = w0;
    out.hvs_primary[1] = w1;
    out.hvs_primary[2] = w2;
    out.hvs_primary[3] = w3;
    out.hvs_primary[4] = w4;
    out.hvs_primary[5] = w5;
    out.hvs_primary[6] = w6;
    out.hvs_primary[7] = w7;

    const uint32_t dbase = kHvsDlist + (dlist_slot & 0xFFFu) * 4u;
    for (uint32_t i = 0u; i < 8u; ++i)
        g_hvs.wr32(dbase + i * 4u, out.hvs_primary[i]);
    g_hvs.wr32(dbase + 8u * 4u, 0x80000000u); /* plane END */
    g_hvs.wr32(dbase + 9u * 4u, 0x80000000u); /* list END */
    asm volatile("dsb sy" ::: "memory");
    g_hvs.wr32(hvs_lptrs_off(d0, ch), dlist_slot & 0xFFFu);

    g_hvs.wr32(ctrl0_off, 1u << 30 /* RESET */);
    const uint32_t ctrl1_off = hvs_ctrl1_off(d0, ch);
    g_hvs.wr32(ctrl1_off, (g_hvs.rd32(ctrl1_off) & ~1u) | (1u << 8 /* BGENB */));
    const uint32_t new_ctrl0 =
        (1u << 31 /* ENB */) | (((timing.width - 1u) & 0x1FFFu) << 16) | ((timing.height - 1u) & 0x1FFFu);
    g_hvs.wr32(ctrl0_off, new_ctrl0);

    /* 4. HDMI 2.0 SCDC Scrambling (> 340 MHz) + VC6 PHY/PLL */
    bool scdc_ok_wr = false;
    if (need_scdc) {
        scdc_ok_wr = write_scdc_reliable(port, 0x03u); /* SCRAMBLING_ENABLE | TMDS_BIT_CLOCK_RATIO */
        pm.hdmi.wr32(kHdmiScramblerCtl, pm.hdmi.rd32(kHdmiScramblerCtl) | 1u);
        pm.scdc_active = true;
    }
    vc6_phy_init(pm, timing.pclk_hz, out.vco_div, out.rm_offset);

    /* 5. HDMI Core Timings + GCP + Unstop Pixel Clock */
    pm.hdmi.wr32(kHdmiSchedulerCtl,
                 pm.hdmi.rd32(kHdmiSchedulerCtl) | kSchedManualFormat | kSchedIgnoreVsyncPred);

    const uint32_t horza = ((timing.h_fp & 0x1FFFu) << 16) | (vpos ? (1u << 15) : 0u) |
                           (hpos ? (1u << 14) : 0u) | (timing.width & 0x3FFFu);
    const uint32_t horzb = ((h_bp & 0x7FFu) << 16) | (timing.h_sw & 0x7FFu);
    const uint32_t verta =
        ((timing.v_sw & 0x1Fu) << 24) | ((timing.v_fp & 0x7Fu) << 16) | (timing.height & 0x1FFFu);
    const uint32_t vertb0 = v_bp & 0x1FFu;
    const uint32_t vertb1 = ((((timing.width + timing.h_blank) >> 1) & 0x3FFFu) << 16) | (v_bp & 0x1FFu);
    pm.hdmi.wr32(kHdmiHorza, horza);
    pm.hdmi.wr32(kHdmiHorzb, horzb);
    pm.hdmi.wr32(kHdmiVerta0, verta);
    pm.hdmi.wr32(kHdmiVerta1, verta);
    pm.hdmi.wr32(kHdmiVertb0, vertb0);
    pm.hdmi.wr32(kHdmiVertb1, vertb1);

    uint32_t dc = pm.hdmi.rd32(kHdmiDeepColorCfg1);
    dc &= ~((0x7u << 8) | 0xFu);
    dc |= (2u << 8); /* INIT_PACK_PHASE=2, COLOR_DEPTH=0 (8 bpc) */
    pm.hdmi.wr32(kHdmiDeepColorCfg1, dc);

    uint32_t gcp1 = pm.hdmi.rd32(kHdmiGcpWord1);
    gcp1 &= ~0xFFFFu;
    gcp1 |= (1u << 4 /* CLEAR_AVMUTE */);
    pm.hdmi.wr32(kHdmiGcpWord1, gcp1);
    pm.hdmi.wr32(kHdmiGcpConfig, pm.hdmi.rd32(kHdmiGcpConfig) | (1u << 31 /* GCP_ENABLE */));

    pm.hdmi.wr32(kHdmiMiscCtl, pm.hdmi.rd32(kHdmiMiscCtl) & ~0xFu); /* pixel_rep = 0 */
    pm.dvp_port.wr32(kDvpClockStop, 0u);

    /* 6. PixelValve Configuration & Enable (BCM2712 PV0/PV1: ppc=1, fifo_depth=64 -> level=46) */
    pm.pv.wr32(kPvControl, pm.pv.rd32(kPvControl) & ~kPvControlEn);
    pm.pv.wr32(kPvControl, pm.pv.rd32(kPvControl) | kPvControlFifoClr);
    pm.pv.wr32(kPvHorza, ((h_bp & 0xFFFFu) << 16) | (timing.h_sw & 0xFFFFu));
    pm.pv.wr32(kPvHorzb, ((timing.h_fp & 0xFFFFu) << 16) | (timing.width & 0xFFFFu));
    pm.pv.wr32(kPvVControl, kPvVControlContinuous | kPvVControlOddTiming);
    pm.pv.wr32(kPvVsyncdEven, 0u);
    pm.pv.wr32(kPvVerta, ((v_bp & 0xFFFFu) << 16) | (timing.v_sw & 0xFFFFu));
    pm.pv.wr32(kPvVertb, ((timing.v_fp & 0xFFFFu) << 16) | (timing.height & 0xFFFFu));
    pm.pv.wr32(kPvMuxCfg, 8u << 2 /* RGB_PIXEL_MUX_MODE_NO_SWAP */);
    pm.pv.wr32(kPvPipeInitCtrl, (1u << 8) | (1u << 4) | 1u);
    const uint32_t pv_ctl = kPvControlFifoClr | (46u << 15 /* FIFO_LEVEL = 64 - 3*6 */) |
                            kPvControlClrAtStart | kPvControlTriggerUnderflow |
                            kPvControlWaitHstart; /* FORMAT_24=0, PIXEL_REP=0, CLK_SELECT=0 */
    pm.pv.wr32(kPvControl, pv_ctl);
    pm.pv.wr32(kPvControl, pv_ctl | kPvControlEn);

    /* 7. Pre-CRTC Enable: RGB Full-Range Unity CSC + HDMI FIFO Master */
    pm.csc.wr32(kCsc12_11, 0x00002000u);
    pm.csc.wr32(kCsc14_13, 0x00000000u);
    pm.csc.wr32(kCsc22_21, 0x20000000u);
    pm.csc.wr32(kCsc24_23, 0x00000000u);
    pm.csc.wr32(kCsc32_31, 0x00000000u);
    pm.csc.wr32(kCsc34_33, 0x00002000u);
    pm.dvp_port.wr32(kDvpVecIfCfg, 0u);
    pm.dvp_port.wr32(kDvpVecIfXbar, 0x354021u);
    pm.csc.wr32(kCscChanCtl, 0u);
    pm.csc.wr32(kCscCtl, (1u << 2 /* ENABLE */) | 3u /* CUSTOM */);
    pm.hdmi.wr32(kHdmiFifoCtl, kFifoMasterSlaveN);

    /* 8. Start PixelValve Video + Unblank HDMI + AVI InfoFrame + Recenter FIFO */
    pm.pv.wr32(kPvVControl, pm.pv.rd32(kPvVControl) | kPvVControlViden);

    uint32_t vctl = g_hd.rd32(addr.hd_vid_ctl_off);
    vctl &= ~(kHdVidCtlVsyncLow | kHdVidCtlHsyncLow);
    vctl |= kHdVidCtlEnable | kHdVidCtlClrRgb | kHdVidCtlUnderflowEn | kHdVidCtlFrameCntRst |
            kHdVidCtlBlankInsEn | (vpos ? 0u : kHdVidCtlVsyncLow) | (hpos ? 0u : kHdVidCtlHsyncLow);
    g_hd.wr32(addr.hd_vid_ctl_off, vctl);
    g_hd.wr32(addr.hd_vid_ctl_off, vctl & ~kHdVidCtlBlankPix);

    if (is_hdmi) {
        pm.hdmi.wr32(kHdmiSchedulerCtl, pm.hdmi.rd32(kHdmiSchedulerCtl) | kSchedModeHdmi);
        (void)poll_reg_eq(pm.hdmi, kHdmiSchedulerCtl, kSchedHdmiActive, kSchedHdmiActive, 200u);
        pm.hdmi.wr32(kHdmiRamPacketConfig, pm.hdmi.rd32(kHdmiRamPacketConfig) | kRamPacketEnable);
        write_avi_infoframe(pm, timing.vic, timing.width, timing.height);
    } else {
        pm.hdmi.wr32(kHdmiSchedulerCtl, pm.hdmi.rd32(kHdmiSchedulerCtl) & ~kSchedModeHdmi);
        (void)poll_reg_eq(pm.hdmi, kHdmiSchedulerCtl, kSchedHdmiActive, 0u, 200u);
    }
    recenter_hdmi_fifo(pm);
    if (need_scdc) {
        /* Active HDMI->DP bridges may reset SCDC during TMDS clock loss or finish MCU boot
         * slightly after DDC EEPROM responds; re-confirm SCDC 0x20 = 0x03 once TMDS is live. */
        kpi_IOSleep(15u);
        if (write_scdc_reliable(port, 0x03u)) scdc_ok_wr = true;
    }

    out.ok = true;
    out.hvs_d0 = d0;
    out.pclk_hz = timing.pclk_hz;
    out.hvs_ctrl0 = g_hvs.rd32(ctrl0_off);
    klog("[malum:kms] HDMI%u native mode %ux%u@%u.%03uHz pclk=%u kHz (%s vco_div=%u rm=0x%x scdc=%u/%u "
         "hvs=0x%08x)\n",
         port, timing.width, timing.height, timing.refresh_mhz / 1000u, timing.refresh_mhz % 1000u,
         timing.pclk_hz / 1000u, d0 ? "D0" : "C0", out.vco_div, out.rm_offset, need_scdc ? 1u : 0u,
         scdc_ok_wr ? 1u : 0u, out.hvs_ctrl0);
    return true;
}

} // namespace ravyn::hdmi_kms
