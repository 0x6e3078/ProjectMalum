/* Radxa ROCK 5B (RK3588) Native HDMI0 (DW-HDMI-QP0 + VOP2 VP0/Esmart0) 1080p60 Display Driver
 * for Project Malum (macOS 27.2.1 vma2).
 *
 * Milestone HDMI-M1:
 *   - Brings up PD_VOP + PD_VO1 + Samsung HDPTXPHY0 (148.5 MHz TMDS) + DW-HDMI-QP0 (AVI VIC 16)
 *     + VOP2 VP0/Esmart0 linear 32-bit BGRA scanout from a 32-bit Low-DRAM framebuffer (0x54000000).
 *   - Draws a clean R/G/B/white calibration bar header + dark console canvas so HDMI0 sync and
 *     channel order are immediately verifiable on the physical monitor.
 *   - Publishes PE_Video via IOPlatformExpert::setConsoleInfo and attaches Apple's IOBootFramebuffer.
 */

#include "rk3588_hdmi_proto.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_hdmi {

bool init_power_clocks_and_phy_1080p60() noexcept;
bool register_iomfb(IOService *prov, uint32_t width, uint32_t height, uint64_t fb_pa, void *fb_va,
                    uint32_t fb_aperture_bytes) noexcept;

namespace {

inline constexpr uint32_t kPEGraphicsMode = 1u;
inline constexpr uint32_t kProvInstanceSize = 0x180u;
inline constexpr uint32_t kIOMapWriteThruCache = 0x00000200u; /* Normal WT -> DC ZVA safe, zero cache flush */
inline constexpr uint32_t kIOMemoryPhysicallyContiguous = 0x00000010u;

CustomMetaClass g_prov_meta{};
uint64_t *g_prov_vptr = nullptr;
void *g_prov_instance = nullptr;

MmioRegion g_vop{};
IOMemoryDescriptor *g_fb_md = nullptr;
IOMemoryMap *g_fb_map = nullptr;
uint32_t *g_fb_va = nullptr;
uint64_t g_fb_pa = 0ULL;
uint32_t g_fb_aperture_bytes = 0u;
bool g_online = false;

const OSMetaClass *prov_get_meta(const void *) noexcept { return g_prov_meta.as_meta(); }
OSObject *alloc_null(const OSMetaClass *) noexcept { return nullptr; }
void dtor_noop(void *) noexcept {}

void rmw32(const MmioRegion &r, uint32_t off, uint32_t mask, uint32_t val) noexcept {
    r.wr32(off, (r.rd32(off) & ~mask) | (val & mask));
}

bool map_framebuffer_32bit(uint32_t width, uint32_t height) noexcept {
    const uint32_t stride = width * 4u;
    const uint32_t frame_bytes = stride * height;
    if (frame_bytes > kFbLowDramSize) return false;

    /* Probe whether XNU's DRAM is in High-DRAM (--mem-gb 12) or Low-DRAM (--mem-gb 3).
     * VOP2 Esmart0 YRGB_MST is 32-bit without IOMMU, so High-DRAM boots use the dedicated
     * Low-DRAM aperture 0x54000000..0x55000000 mapped kIOMapWriteThruCache (DC ZVA safe). */
    uint64_t probe_pa = 0ULL;
    if (auto *probe = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kHostPageSize, kHostPageSize)) {
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(probe);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) == kIOReturnSuccess) {
            IOByteCount len = 0u;
            probe_pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &len, 0u);
            kpi_IOGeneralMemoryDescriptor_complete(md, kIODirectionInOut);
        }
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(probe));
    }

    if (probe_pa != 0ULL && probe_pa < 0x100000000ULL) {
        /* 3 GiB Low-DRAM boot: allocate a 32-bit physically contiguous buffer directly from XNU. */
        const size_t alloc_sz = (frame_bytes + kHostPageSize - 1u) & ~(kHostPageSize - 1u);
        auto *bmd = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut | kIOMemoryPhysicallyContiguous,
                                                             alloc_sz, kHostPageSize);
        if (!bmd) return false;
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return false;
        IOByteCount seg_len = 0u;
        const uint64_t pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        if (pa == 0ULL || pa >= 0x100000000ULL || seg_len < frame_bytes) return false;
        g_fb_md = md;
        g_fb_pa = pa;
        g_fb_va = static_cast<uint32_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(bmd));
        g_fb_aperture_bytes = static_cast<uint32_t>(alloc_sz);
        if (!g_fb_va) return false;
        return true;
    }

    g_fb_md = kpi_IOMemoryDescriptor_withPhysicalAddress(kFbLowDramBase, kFbLowDramSize, kIODirectionInOut);
    if (!g_fb_md) return false;
    g_fb_map = kpi_IOMemoryDescriptor_map(g_fb_md, kIOMapWriteThruCache);
    if (!g_fb_map) return false;
    const uintptr_t va = kpi_IOMemoryMap_getVirtualAddress(g_fb_map);
    if (va == 0u) return false;
    g_fb_pa = kFbLowDramBase;
    g_fb_va = reinterpret_cast<uint32_t *>(va);
    g_fb_aperture_bytes = kFbLowDramSize;
    return true;
}

/* Render a clean RGB calibration strip (top 64 px) + deep charcoal canvas (BGRA = 0xFFRRGGBB). */
void draw_bringup_pattern(uint32_t *fb, uint32_t w, uint32_t h) noexcept {
    constexpr uint32_t kBg = 0xFF141820u;
    constexpr uint32_t kBorder = 0xFF3A86FFu;
    constexpr uint32_t kBars[8] = {
        0xFFFF0000u, /* Red */
        0xFF00FF00u, /* Green */
        0xFF0000FFu, /* Blue */
        0xFFFFFFFFu, /* White */
        0xFFFFFF00u, /* Yellow */
        0xFF00FFFFu, /* Cyan */
        0xFFFF00FFu, /* Magenta */
        0xFF202020u, /* Dark Gray */
    };
    const uint32_t bar_w = w / 8u;
    for (uint32_t y = 0u; y < h; ++y) {
        uint32_t *row = fb + static_cast<size_t>(y) * w;
        const bool is_border_y = (y < 4u) || (y >= h - 4u);
        if (is_border_y) {
            for (uint32_t x = 0u; x < w; ++x) row[x] = kBorder;
            continue;
        }
        if (y >= 4u && y < 68u) {
            for (uint32_t x = 0u; x < w; ++x) {
                const bool is_border_x = (x < 4u) || (x >= w - 4u);
                const uint32_t bi = (x / bar_w) & 7u;
                row[x] = is_border_x ? kBorder : kBars[bi];
            }
            continue;
        }
        for (uint32_t x = 0u; x < w; ++x) {
            row[x] = (x < 4u || x >= w - 4u) ? kBorder : kBg;
        }
    }
    cpu_cache_clean_inv(fb, static_cast<size_t>(w) * h * 4u);
}

bool configure_hdmi0_and_vop2_1080p60(uint32_t fb_pa_32) noexcept {
    MmioRegion sys_grf{}, vop_grf{}, vo1_grf{}, hdmi{};
    if (!sys_grf.map(kSysGrfPhys, 0x1000u) || !vop_grf.map(kVopGrfPhys, 0x1000u) ||
        !vo1_grf.map(kVo1GrfPhys, 0x1000u) || !hdmi.map(kHdmi0Phys, 0x4000u) ||
        (!g_vop.valid() && !g_vop.map(kVop2Phys, 0x2000u))) {
        klog("[RK3588-HDMI] failed to map GRF/HDMI0/VOP2 MMIO\n");
        return false;
    }
    const MmioRegion &vop = g_vop;

    /* 1. Rockchip GRF wiring for HDMI0 (dw_hdmi_qp-rockchip.c + rockchip_drm_vop2.c). */
    vo1_grf.wr32(kVo1GrfCon3, hiword_update(kVo1Con3Hdmi0Init, kVo1Con3Hdmi0Init));
    sys_grf.wr32(kSysGrfSocCon7, hiword_update(kSetHpdPathMask, kSetHpdPathMask));
    vo1_grf.wr32(kVo1GrfCon9, hiword_update(kVo1Con9Hdmi0Grant, kVo1Con9Hdmi0Grant));
    sys_grf.wr32(kSysGrfSocCon2, hiword_update(kHdmi0HpdIntClr | kHdmi0HpdIntMsk,
                                               kHdmi0HpdIntClr | kHdmi0HpdIntMsk));
    /* VOP_GRF CON2 bit 1 = HDMI0 select; VO1_GRF CON0 bits [6:5] = 0 (+HSync/+VSync for 1080p60). */
    vop_grf.wr32(kVopGrfCon2, hiword_update(1u << 1, 1u << 1));
    vo1_grf.wr32(kVo1GrfCon0, hiword_update(0u, 3u << 5));

    const uint32_t core_id = hdmi.rd32(kHdmiCoreId);
    const bool hpd_high = (sys_grf.rd32(kSysGrfSocStatus1) & kHdmi0LevelInt) != 0u;
    klog("[RK3588-HDMI] DW-HDMI-QP0 CORE_ID=0x%08x HPD=%u\n", core_id, hpd_high ? 1u : 0u);

    /* 2. Initialize DW-HDMI-QP0 Main Unit (safe before VOP2 pixel/video clocks are active). */
    hdmi.wr32(kHdmiMainunit0IntMaskN, 0u);
    hdmi.wr32(kHdmiMainunit1IntMaskN, 0u);
    hdmi.wr32(kHdmiTimerBaseConfig0, 428571429u);
    rmw32(hdmi, kHdmiGlobalSwdisable, kHdmiAvpVideoSwdisable, 0u);
    hdmi.wr32(kHdmiI2cmControl0, 0x01u);
    hdmi.wr32(kHdmiI2cmFmSclConfig0, 0x085C085Cu);
    rmw32(hdmi, kHdmiI2cmInterfaceCtrl0, 1u, 0u);
    hdmi.wr32(kHdmiMainunit1IntClear, 0x05u);

    /* 3. Enable VOP2 internal power domains and disable auto-gating (rockchip_drm_vop2.c).
     * VOP2 VP0->HDMI0 must be active before accessing DW-HDMI-QP0 AVPUNIT (0x0800..0x0FFF)
     * so IPI_CLK and VIDQPCLK are running and locked in CMU_STATUS. */
    rmw32(vop, kVopSysPdCtrl, kVopSysPdAllMask, 0u);
    vop.wr32(kVopRegCfgDone, kVopCfgDoneGlb);
    rmw32(vop, kVopSysAutoGatingCtrl, kVopAutoGatingEn, 0u);

    /* 4. Route VP0 -> HDMI0 with RK3588 HDMI RGB clock dividers (dclk_core=div4, if_dclk=div4, if_pclk=div2). */
    vop.wr32(kVopVp0Base + kVpClkCtrl, (0u << 2) | 2u); /* dclk_out_div=0 (div1), dclk_core_div=2 (div4) */
    rmw32(vop, kVopDspIfCtrl, (3u << 16) | (1u << 18), (2u << 16) | (1u << 18));
    rmw32(vop, kVopDspIfEn, (3u << 16) | kVopDspIfEnHdmi0, kVopDspIfEnHdmi0); /* HDMI0 mux = VP0 (0) */
    rmw32(vop, kVopDspIfPol, kVopDspIfPolCfgDoneImd, kVopDspIfPolCfgDoneImd);

    /* 5. Program VP0 1920x1080@60Hz timings & post-scaler 1:1 bypass. */
    const uint32_t hact = vop2_hact_st_end(kTiming1080p60);
    const uint32_t vact = vop2_vact_st_end(kTiming1080p60);
    const uint32_t vact_end = vact & 0xFFFFu;
    vop.wr32(kVopVp0Base + kVpDspBg, 0u);
    vop.wr32(kVopVp0Base + kVpDspHtotalHsEnd, vop2_htotal_hs_end(kTiming1080p60));
    vop.wr32(kVopVp0Base + kVpDspHactStEnd, hact);
    vop.wr32(kVopVp0Base + kVpDspVtotalVsEnd, vop2_vtotal_vs_end(kTiming1080p60));
    vop.wr32(kVopVp0Base + kVpDspVactStEnd, vact);
    vop.wr32(kVopVp0LineFlag, (vact_end << 16) | vact_end);
    vop.wr32(kVopVp0Base + kVpMipiCtrl, 0u);

    vop.wr32(kVopVp0BgMixCtrl, kVopVp0BgDlySdr << 24);
    vop.wr32(kVopVp0Base + kVpPreScanHtiming, vop2_pre_scan_htiming(kTiming1080p60, kVopVp0BgDlySdr));
    vop.wr32(kVopVp0Base + kVpPostDspHactInfo, hact);
    vop.wr32(kVopVp0Base + kVpPostDspVactInfo, vact);
    vop.wr32(kVopVp0Base + kVpPostSclFactorYrgb, 0x10001000u);
    vop.wr32(kVopVp0Base + kVpPostSclCtrl, 0u);

    /* 6. Overlay mixer: bind Esmart0 (layer_sel_id=2) to VP0 Layer 0, distinct IDs on layers 1..7. */
    vop.wr32(kVopOvlCtrl, kVopOvlLayerSelRegdoneImd);
    /* PORT0_MUX=0 (1 layer), PORT1_MUX=8 (off), PORT2_MUX=8 (off), ESMART0 [25:24]=0 (VP0). */
    vop.wr32(kVopOvlPortSel, (8u << 8) | (8u << 4) | 0u);
    vop.wr32(kVopOvlLayerSel, 0x76543100u | kVopEsmart0LayerSelId);
    vop.wr32(kVopSmartDlyNum, kVopEsmart0Dly);

    /* 7. Program Esmart0 linear 32-bit XRGB8888/BGRA scanout at fb_pa_32. */
    const uint32_t info = vop2_act_dsp_info(kTiming1080p60.hdisplay, kTiming1080p60.vdisplay);
    vop.wr32(kVopEsmart0Base + kSmartCtrl0, 0u);
    vop.wr32(kVopEsmart0Base + kSmartCtrl1, (0x0Bu << 12) | (0x0Au << 4));
    vop.wr32(kVopEsmart0Base + kSmartAxiCtrl, 0u);
    vop.wr32(kVopEsmart0Base + kSmartColorKeyCtrl, 0u);
    vop.wr32(kVopEsmart0Base + kSmartReg0SclCtrl, 0u);
    vop.wr32(kVopEsmart0Base + kSmartReg0YrgbMst, fb_pa_32);
    vop.wr32(kVopEsmart0Base + kSmartReg0Vir, vop2_vir_stride_words(kTiming1080p60.hdisplay * 4u));
    vop.wr32(kVopEsmart0Base + kSmartReg0ActInfo, info);
    vop.wr32(kVopEsmart0Base + kSmartReg0DspInfo, info);
    vop.wr32(kVopEsmart0Base + kSmartReg0DspSt, 0u);
    vop.wr32(kVopEsmart0Base + kSmartReg0Ctrl, 1u); /* WIN0_EN=1, FMT=0 (ARGB8888/BGRA), RB_SWAP=0 */

    /* 8. Clear VP0 standby, set 10-bit-capable AAAA RGB output mode, and latch REG_CFG_DONE. */
    vop.wr32(kVopVp0Base + kVpDspCtrl, kVopOutModeAaaa);
    vop.wr32(kVopRegCfgDone, kVopCfgDoneGlb | (1u << 16) | 1u);
    klog("[RK3588-HDMI] VOP2 VP0+Esmart0 active: 1920x1080@60Hz BGRA fb_pa=0x%08x\n", fb_pa_32);

    /* 9. Wait for DW-HDMI-QP0 CMU to lock IPI/VIDQP/LINKQP clocks before touching AVPUNIT (0x0800+).
     * Fail closed if any AVP clock stays off instead of risking an AXI SLVERR abort at 0x08E0. */
    uint32_t cmu = 0u;
    for (uint32_t i = 0u; i < 500u; ++i) {
        cmu = hdmi.rd32(kHdmiCmuStatus);
        if (dw_hdmi_qp_avp_clocks_ready(cmu)) break;
        udelay(100u);
    }
    klog("[RK3588-HDMI] CMU=0x%08x ipi=%u vid=%u link=%u rst=0x%08x/0x%08x/0x%08x swdis=0x%08x\n", cmu,
         hdmi.rd32(kHdmiCmuIpiClkFreq), hdmi.rd32(kHdmiCmuVidqpClkFreq), hdmi.rd32(kHdmiCmuLinkqpClkFreq),
         hdmi.rd32(kHdmiResetMgrStatus0), hdmi.rd32(kHdmiResetMgrStatus1), hdmi.rd32(kHdmiResetMgrStatus2),
         hdmi.rd32(kHdmiGlobalSwdisable));
    if (!dw_hdmi_qp_avp_clocks_ready(cmu)) {
        klog("[RK3588-HDMI] AVP clocks not locked in CMU_STATUS (0x%08x) -- skipping AVPUNIT safely\n", cmu);
        return false;
    }

    /* 10. Bypass HDCP2, select HDMI mode, and transmit CEA-861 VIC 16 AVI InfoFrame. */
    rmw32(hdmi, kHdmiHdcp2LogicConfig0, kHdmiHdcp2Bypass, kHdmiHdcp2Bypass);
    rmw32(hdmi, kHdmiLinkConfig0, kHdmiOpmodeDvi, 0u);

    uint8_t avi[17]{};
    uint32_t avi_regs[5]{};
    build_avi_infoframe(kTiming1080p60.vic, avi);
    pack_dw_hdmi_qp_avi(avi, avi_regs);
    rmw32(hdmi, kHdmiPktschedPktEn, kHdmiPktschedAviTxEn | kHdmiPktschedGcpTxEn, 0u);
    for (uint32_t i = 0u; i < 5u; ++i) {
        hdmi.wr32(kHdmiPktAviContents0 + i * 4u, avi_regs[i]);
    }
    rmw32(hdmi, kHdmiPktschedPktConfig1, kHdmiPktschedAviFieldrate, 0u);
    rmw32(hdmi, kHdmiPktschedPktEn, kHdmiPktschedAviTxEn | kHdmiPktschedGcpTxEn,
          kHdmiPktschedAviTxEn | kHdmiPktschedGcpTxEn);
    klog("[RK3588-HDMI] DW-HDMI-QP0 AVPUNIT configured (HDCP2_BYPASS=1, HDMI VIC %u AVI TX ON)\n",
         static_cast<unsigned>(kTiming1080p60.vic));
    return true;
}

void attach_boot_framebuffer(uint32_t width, uint32_t height, uint64_t fb_pa, void *fb_va) noexcept {
    IOService *platform = kpi_IOService_getPlatform();
    IOService *resources = kpi_IOService_getResourceService();
    if (!platform || !resources) return;

    const uint32_t stride = width * 4u;
    PE_Video vid{};
    mem_zero(&vid, sizeof(vid));
    vid.v_baseAddr = static_cast<unsigned long>(fb_pa);
    vid.v_rowBytes = stride;
    vid.v_width = width;
    vid.v_height = height;
    vid.v_depth = 32ul;
    vid.v_display = 1ul;
    vid.v_length = static_cast<unsigned long>(stride) * height;
    (void)kpi_IOPlatformExpert_setConsoleInfo(platform, &vid, kPEGraphicsMode);

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool meta_ok =
        g_prov_meta.init("RavynRk3588Display", &kpi_gMetaClass_IOService, kProvInstanceSize, alloc_null);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok) return;

    g_prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_prov_instance = kpi_IOMallocData(kProvInstanceSize);
    if (!g_prov_vptr || !g_prov_instance) return;

    mem_zero(g_prov_instance, kProvInstanceSize);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD1, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD0, dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotGetMetaClass, prov_get_meta);
    auto *prov = static_cast<IOService *>(g_prov_instance);
    kpi_IOService_ctor(prov, g_prov_meta.as_meta());
    install_vptr(prov, g_prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_prov_meta.as_meta());
    if (!kpi_IOService_init(prov, nullptr)) return;
    kpi_IORegistryEntry_setName(prov, "RavynRk3588Display", nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "IOClass", "RavynRk3588Display");
    kpi_IORegistryEntry_setPropStr(prov, "device_type", "display");
    kpi_IORegistryEntry_setPropU64(prov, "AAPL,boot-display", 1ULL, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "width", width, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "height", height, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "stride", stride, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "framebuffer-pa", fb_pa, 64u);
    if (!kpi_IOService_attach(prov, resources)) return;
    kpi_IOService_start(prov, resources);
    kpi_IOService_registerService(prov, 0u);

    IOService *fb = kpi_IOBootFramebuffer_alloc(&kpi_gMetaClass_IOBootFramebuffer);
    if (fb && kpi_IOService_init(fb, nullptr) && kpi_IOService_attach(fb, prov)) {
        int32_t score = 0;
        const auto *fb_vt = *reinterpret_cast<const uint64_t *const *>(fb);
        using StartFn = bool (*)(IOService *, IOService *);
        const auto start_fn = reinterpret_cast<StartFn>(fb_vt[kpi::kSlotStart]);
        if (kpi_IOBootFramebuffer_probe(fb, prov, &score) && start_fn(fb, prov)) {
            kpi_IOService_registerService(fb, 0u);
            klog("[RK3588-HDMI] ONLINE! IOBootFramebuffer attached (%ux%u BGRA @ 0x%llx)\n", width, height,
                 static_cast<unsigned long long>(fb_pa));
        } else {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(fb));
        }
    }
    (void)register_iomfb(prov, width, height, fb_pa, fb_va, g_fb_aperture_bytes);
}

} // namespace

void vop2_flip_fb(uint32_t fb_pa_32) noexcept {
    if (!g_vop.valid() || fb_pa_32 == 0u) return;
    g_vop.wr32(kVopEsmart0Base + kSmartReg0YrgbMst, fb_pa_32);
    g_vop.wr32(kVopRegCfgDone, kVopCfgDoneGlb | (1u << 16) | 1u);
}

void vop2_set_standby(bool standby) noexcept {
    if (!g_vop.valid()) return;
    const uint32_t val = kVopOutModeAaaa | (standby ? (1u << 31) : 0u);
    g_vop.wr32(kVopVp0Base + kVpDspCtrl, val);
    g_vop.wr32(kVopRegCfgDone, kVopCfgDoneGlb | (1u << 16) | 1u);
}

bool get_fb_snapshot(uint64_t &pa, uint32_t &w, uint32_t &h, uint32_t &stride, uint32_t &size) noexcept {
    if (!g_online || g_fb_pa == 0ULL) return false;
    pa = g_fb_pa;
    w = kTiming1080p60.hdisplay;
    h = kTiming1080p60.vdisplay;
    stride = w * 4u;
    size = stride * h;
    return true;
}

IOMemoryDescriptor *retain_primary_fb_md() noexcept {
    if (!g_online || g_fb_pa == 0ULL) return nullptr;
    const uint32_t frame_bytes = kTiming1080p60.hdisplay * kTiming1080p60.vdisplay * 4u;
    return kpi_IOMemoryDescriptor_withPhysicalAddress(g_fb_pa, frame_bytes, kIODirectionInOut);
}

bool register_display() noexcept {
    if (g_online) return true;

    if (!map_framebuffer_32bit(kTiming1080p60.hdisplay, kTiming1080p60.vdisplay)) {
        klog("[RK3588-HDMI] failed to map 32-bit Low-DRAM framebuffer\n");
        return false;
    }
    draw_bringup_pattern(g_fb_va, kTiming1080p60.hdisplay, kTiming1080p60.vdisplay);

    if (!init_power_clocks_and_phy_1080p60()) {
        return false;
    }
    if (!configure_hdmi0_and_vop2_1080p60(static_cast<uint32_t>(g_fb_pa))) {
        return false;
    }

    attach_boot_framebuffer(kTiming1080p60.hdisplay, kTiming1080p60.vdisplay, g_fb_pa, g_fb_va);
    g_online = true;
    return true;
}

} // namespace ravyn::rk3588_hdmi
