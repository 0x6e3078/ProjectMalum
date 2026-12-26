/* Radxa ROCK 5B (RK3588) USB 2.0 OHCI Host Controller Driver.
 *
 * Apple's arm64e macOS 27.2.1 (vma2) kernelcache ships only xHCI host drivers (no AppleUSBEHCI
 * or AppleUSBOHCI). RK3588's USB 2.0 host ports are wired to EHCI + companion OHCI controllers:
 *   - usb_host0: EHCI @ 0xFC800000, OHCI @ 0xFC840000, u2phy2 @ 0xFD5D8000 (onboard 4-port hub)
 *   - usb_host1: EHCI @ 0xFC880000, OHCI @ 0xFC8C0000, u2phy3 @ 0xFD5DC000 (vcc5v0_host GPIO4_B0)
 *
 * Halting EHCI with CONFIGFLAG=0 routes all ports to companion OHCI. Interrupt-IN completions
 * are retired strictly via OHCI 1.0a §5.2.9 HCCA->done_head (WDH) into a 4-TD ring per HID
 * endpoint so software never recycles a TD still on the controller's internal HcDoneHead list.
 */

#include <stddef.h>
#include <stdint.h>

#include "hid_report_fixup.hpp"
#include "rk3588_usb2_hid.hpp"
#include "rk3588_usb2_ohci_proto.hpp"
#include "usb_protocol.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::rk3588_usb2 {
namespace {

constexpr uint32_t kMaxHubPorts = 8u;
constexpr uint32_t kIOMapWriteThruCache = 0x200u;
constexpr uint32_t kMaxPortResetTries = 5u;
constexpr uint32_t kCtrlBufMax = 1024u;
constexpr uint32_t kMaxDoneBatch = 64u;

/* Per-controller 64 KiB 32-bit DMA arena layout (Normal Non-Cacheable, < 4 GiB):
 *   0x0000..0x00FF : OhciHcca (256 B aligned)
 *   0x0100..0x010F : Control OhciEd
 *   0x0120..0x015F : 4 Control OhciTds (SETUP, DATA, STATUS, TAIL)
 *   0x0200..0x027F : 8 Interrupt OhciEds (pre-linked into HCCA IntTable, toggled via sKip)
 *   0x0300..0x04FF : 32 Interrupt OhciTds (8 slots x 4-TD ring)
 *   0x0600..0x0607 : 8-byte USB SETUP packet buffer
 *   0x0640..0x0A3F : 1024-byte Control DATA buffer (strictly inside page 0)
 *   0x1000..0x17FF : 32 x 64-byte Interrupt-IN report buffers (8 slots x 4 buffers) */
constexpr uint32_t kOffHcca = 0x0000u;
constexpr uint32_t kOffCtrlEd = 0x0100u;
constexpr uint32_t kOffCtrlTds = 0x0120u;
constexpr uint32_t kOffIntrEds = 0x0200u;
constexpr uint32_t kOffIntrTds = 0x0300u;
constexpr uint32_t kOffSetupBuf = 0x0600u;
constexpr uint32_t kOffCtrlData = 0x0640u;
constexpr uint32_t kOffIntrBufs = 0x1000u;

static_assert(kOffIntrTds + kMaxHidPerHc * kTdsPerHidSlot * sizeof(OhciTd) <= kOffSetupBuf,
              "OHCI interrupt TD table overlaps setup buffer");
static_assert(kOffCtrlData + kCtrlBufMax <= 0x1000u, "OHCI control DATA buffer must not cross 4 KiB page");
static_assert(kOffIntrBufs + kMaxHidPerHc * kTdsPerHidSlot * kHidBufStride <= kOhciArenaBytesPerHc,
              "OHCI arena overflow");

struct ControllerDesc {
    uint64_t ehci_phys;
    uint64_t ohci_phys;
    uint64_t u2phy_grf_phys;
    uint16_t pmu1_rst_bit;
    const char *name;
};

constexpr ControllerDesc kDesc[kNumOhciControllers] = {
    {kEhci0Phys, kOhci0Phys, kU2Phy2GrfPhys, kSrstOtgPhyU2_0Bit, "usb_host0"},
    {kEhci1Phys, kOhci1Phys, kU2Phy3GrfPhys, kSrstOtgPhyU2_1Bit, "usb_host1"},
};

struct OhciController {
    bool online;
    bool in_ctrl_xfer;
    uint8_t idx;
    uint8_t num_ports;
    uint8_t next_addr;
    MmioRegion ehci;
    MmioRegion ohci;
    uint32_t arena_pa; /* strictly 32-bit PA */
    uint8_t *arena_va;
    bool root_enumerated;
    uint8_t root_tries;
    uint8_t hub_addr;
    uint8_t hub_nports;
    uint16_t hub_mps0;
    uint8_t hub_port_addr[kMaxHubPorts];
    uint8_t hub_port_tries[kMaxHubPorts];
    HidSlot hid[kMaxHidPerHc];
};

struct DriverState {
    OhciController hc[kNumOhciControllers];
    IOMemoryDescriptor *dma_md;
    IOMemoryMap *dma_map;
    IOBufferMemoryDescriptor *dma_bmd;
};

DriverState *g_usb2 = nullptr;

uint64_t probe_kernel_pa(const void *va) noexcept {
    uint64_t par = 1ULL;
    __asm__ volatile("at s1e1r, %1\nisb\nmrs %0, par_el1\n" : "=r"(par) : "r"(va) : "memory");
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000FFFFFFFFF000ULL) | (reinterpret_cast<uintptr_t>(va) & 0xFFFULL);
}

/* =========================================================================
 * RK3588 CRU, u2phy2/u2phy3, and VBUS Hardware Bring-Up
 * ========================================================================= */
void pulse_pmu1_phy_reset(const MmioRegion &pmu1cru, uint16_t bit) noexcept {
    pmu1cru.wr32(kPmu1CruSoftrstCon04, hiword_update(bit, bit));
    kpi_IODelay(10u);
    pmu1cru.wr32(kPmu1CruSoftrstCon04, hiword_update(0u, bit));
    kpi_IODelay(200u);
}

void init_clocks_and_phys() noexcept {
    MmioRegion cru;
    if (cru.map(kCruPhys, 0x1000u)) {
        cru.wr32(kCruClkGate42, hiword_update(0u, kUsb2ClkGate42Mask));
        cru.wr32(kCruSoftRst42, hiword_update(0u, kUsb2SoftRst42Mask));
        cru.wr32(kCruSoftRst43, hiword_update(0u, kUsb2SoftRst43Mask));
        cru.wr32(kCruSoftRst72, hiword_update(0u, kUsb2SoftRst72Mask));
        __asm__ volatile("dsb sy" ::: "memory");
        kpi_IODelay(100u);
    } else {
        klog("[RK3588-USB2] warning: CRU @ %#llx map failed\n", static_cast<unsigned long long>(kCruPhys));
    }

    MmioRegion gpio4;
    if (gpio4.map(kGpio4Phys, 0x100u)) {
        const uint32_t ddr = gpio4.rd32(0x08u);
        const uint32_t dr = gpio4.rd32(0x00u);
        if ((ddr & kGpio4VbusBit) == 0u || (dr & kGpio4VbusBit) == 0u) {
            gpio4.wr32(0x08u, (kGpio4VbusBit << 16) | kGpio4VbusBit);
            gpio4.wr32(0x00u, (kGpio4VbusBit << 16) | kGpio4VbusBit);
            kpi_IOSleep(50u);
            klog("[RK3588-USB2] enabled vcc5v0_host (GPIO4_B0)\n");
        }
    }

    MmioRegion pmu1cru;
    const bool have_pmu1 = pmu1cru.map(kPmu1CruPhys, 0x1000u);

    for (uint32_t i = 0u; i < kNumOhciControllers; ++i) {
        MmioRegion grf;
        if (!grf.map(kDesc[i].u2phy_grf_phys, 0x100u)) {
            klog("[RK3588-USB2] u2phy%u_grf @ %#llx map failed\n", i + 2u,
                 static_cast<unsigned long long>(kDesc[i].u2phy_grf_phys));
            continue;
        }
        const uint32_t c0_0 = grf.rd32(kU2PhyCon0);
        const uint32_t c2_0 = grf.rd32(kU2PhyCon2);
        const uint32_t c3_0 = grf.rd32(kU2PhyCon3);
        const uint32_t st_0 = grf.rd32(kU2PhyStatus);

        grf.wr32(kU2PhyCon2, hiword_update(0u, 1u << 13));
        if (have_pmu1) pulse_pmu1_phy_reset(pmu1cru, kDesc[i].pmu1_rst_bit);

        grf.wr32(kU2PhyCon3, hiword_update(0x0014u, 0x001Fu));
        grf.wr32(kU2PhyCon1, hiword_update(0x0900u, 0x0F00u));
        grf.wr32(kU2PhyCon2, hiword_update(0x0010u, 0x0018u));

        grf.wr32(kU2PhyCon0, hiword_update(0u, 1u << 0));
        grf.wr32(kU2PhyCon2, hiword_update(0u, 1u << 2));
        if (have_pmu1) pulse_pmu1_phy_reset(pmu1cru, kDesc[i].pmu1_rst_bit);
        kpi_IODelay(2000u);

        klog("[RK3588-USB2] u2phy%u online: con0=%#x->%#x con2=%#x->%#x con3=%#x->%#x st=%#x->%#x\n", i + 2u,
             c0_0, grf.rd32(kU2PhyCon0), c2_0, grf.rd32(kU2PhyCon2), c3_0, grf.rd32(kU2PhyCon3), st_0,
             grf.rd32(kU2PhyStatus));
    }
}

bool alloc_dma_arenas() noexcept {
    const uint64_t kpa = probe_kernel_pa(g_usb2);
    uint64_t base_pa = 0ULL;
    uintptr_t base_va = 0u;

    if (kpa >= 0x100000000ULL) {
        g_usb2->dma_md =
            kpi_IOMemoryDescriptor_withPhysicalAddress(kOhciLowDramPhys, kOhciLowDramBytes, kIODirectionInOut);
        if (!g_usb2->dma_md) return false;
        g_usb2->dma_map = kpi_IOMemoryDescriptor_map(g_usb2->dma_md, kIOMapWriteThruCache);
        if (!g_usb2->dma_map) return false;
        base_pa = kOhciLowDramPhys;
        base_va = kpi_IOMemoryMap_getVirtualAddress(g_usb2->dma_map);
    } else {
        g_usb2->dma_bmd = kpi_IOBufferMemoryDescriptor_withOptions(
            kIODirectionInOut | 0x00000010u /* kIOMemoryPhysicallyContiguous */, kOhciLowDramBytes, kHostPageSize);
        if (!g_usb2->dma_bmd) return false;
        auto *md = reinterpret_cast<IOMemoryDescriptor *>(g_usb2->dma_bmd);
        if (kpi_IOGeneralMemoryDescriptor_prepare(md, kIODirectionInOut) != kIOReturnSuccess) return false;
        IOByteCount seg_len = 0u;
        base_pa = kpi_IOGeneralMemoryDescriptor_getPhysicalSegment(md, 0u, &seg_len, 0u);
        if (base_pa == 0ULL || base_pa >= 0x100000000ULL || seg_len < kOhciLowDramBytes) return false;
        void *cached = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(g_usb2->dma_bmd);
        if (cached) {
            mem_zero(cached, kOhciLowDramBytes);
            cpu_cache_clean_inv(cached, kOhciLowDramBytes);
        }
        base_va = kpi_ml_io_map(base_pa, kOhciLowDramBytes);
    }

    if (!base_va || base_pa == 0ULL || base_pa + kOhciLowDramBytes > 0x100000000ULL) return false;
    mem_zero(reinterpret_cast<void *>(base_va), kOhciLowDramBytes);
    __asm__ volatile("dsb sy" ::: "memory");

    for (uint32_t i = 0u; i < kNumOhciControllers; ++i) {
        g_usb2->hc[i].arena_pa = static_cast<uint32_t>(base_pa + i * kOhciArenaBytesPerHc);
        g_usb2->hc[i].arena_va = reinterpret_cast<uint8_t *>(base_va + i * kOhciArenaBytesPerHc);
    }
    klog("[RK3588-USB2] 32-bit OHCI DMA arena online: PA=%#llx +%uKiB -> VA=%p\n",
         static_cast<unsigned long long>(base_pa), kOhciLowDramBytes >> 10,
         reinterpret_cast<const void *>(base_va));
    return true;
}

/* =========================================================================
 * OHCI 1.0a Arena Pointers, Done Queue Drain, Init, and Control Transfers
 * ========================================================================= */
inline OhciHcca *hc_hcca(OhciController &hc) noexcept { return reinterpret_cast<OhciHcca *>(hc.arena_va + kOffHcca); }
inline OhciEd *hc_ctrl_ed(OhciController &hc) noexcept { return reinterpret_cast<OhciEd *>(hc.arena_va + kOffCtrlEd); }
inline OhciTd *hc_ctrl_td(OhciController &hc, uint32_t i) noexcept {
    return reinterpret_cast<OhciTd *>(hc.arena_va + kOffCtrlTds + i * sizeof(OhciTd));
}
inline uint32_t hc_ctrl_td_pa(const OhciController &hc, uint32_t i) noexcept {
    return hc.arena_pa + kOffCtrlTds + i * static_cast<uint32_t>(sizeof(OhciTd));
}
inline OhciEd *hc_intr_ed(OhciController &hc, uint32_t s) noexcept {
    return reinterpret_cast<OhciEd *>(hc.arena_va + kOffIntrEds + s * sizeof(OhciEd));
}
inline uint32_t hc_intr_ed_pa(const OhciController &hc, uint32_t s) noexcept {
    return hc.arena_pa + kOffIntrEds + s * static_cast<uint32_t>(sizeof(OhciEd));
}
inline OhciTd *hc_intr_td(OhciController &hc, uint32_t s, uint32_t i) noexcept {
    return reinterpret_cast<OhciTd *>(hc.arena_va + kOffIntrTds + (s * kTdsPerHidSlot + i) * sizeof(OhciTd));
}
inline uint32_t hc_intr_td_pa(const OhciController &hc, uint32_t s, uint32_t i) noexcept {
    return hc.arena_pa + kOffIntrTds + (s * kTdsPerHidSlot + i) * static_cast<uint32_t>(sizeof(OhciTd));
}
inline uint8_t *hc_intr_buf(OhciController &hc, uint32_t s, uint32_t i) noexcept {
    return hc.arena_va + kOffIntrBufs + (s * kTdsPerHidSlot + i) * kHidBufStride;
}
inline uint32_t hc_intr_buf_pa(const OhciController &hc, uint32_t s, uint32_t i) noexcept {
    return hc.arena_pa + kOffIntrBufs + (s * kTdsPerHidSlot + i) * kHidBufStride;
}

void drain_done_queue(OhciController &hc, bool &any_event) noexcept;
bool ohci_control_xfer(OhciController &hc, uint8_t dev_addr, bool low_speed, uint16_t mps0, uint8_t bmReq,
                       uint8_t bReq, uint16_t wVal, uint16_t wIdx, uint16_t wLen, uint8_t *data,
                       uint32_t *out_got, uint32_t *out_cc = nullptr) noexcept;

bool init_ohci_controller(OhciController &hc, uint8_t idx) noexcept {
    hc.idx = idx;
    hc.next_addr = 1u;
    hc.hub_mps0 = 8u;

    /* 1. Route root port from EHCI to companion OHCI (CONFIGFLAG = 0). */
    if (hc.ehci.map(kDesc[idx].ehci_phys, 0x1000u)) {
        const uint32_t cap0 = hc.ehci.rd32(0x00u);
        const uint32_t caplen = cap0 & 0xFFu;
        if (caplen >= 0x10u && caplen <= 0x80u) {
            const uint32_t cmd = hc.ehci.rd32(caplen + kEhciOpUsbCmd);
            hc.ehci.wr32(caplen + kEhciOpUsbCmd, cmd & ~1u);
            for (uint32_t t = 0u; t < 200u; ++t) {
                if ((hc.ehci.rd32(caplen + kEhciOpUsbSts) & (1u << 12)) != 0u) break;
                kpi_IODelay(100u);
            }
            hc.ehci.wr32(caplen + kEhciOpUsbCmd, 1u << 1 /* HCRESET */);
            for (uint32_t t = 0u; t < 500u; ++t) {
                if ((hc.ehci.rd32(caplen + kEhciOpUsbCmd) & (1u << 1)) == 0u) break;
                kpi_IODelay(100u);
            }
            hc.ehci.wr32(caplen + kEhciOpConfigFlag, 0u);
            __asm__ volatile("dsb sy" ::: "memory");
        }
    }

    /* 2. Probe & reset OHCI 1.0a controller. */
    if (!hc.ohci.map(kDesc[idx].ohci_phys, 0x1000u)) {
        klog("[RK3588-USB2] OHCI%u @ %#llx map failed\n", idx,
             static_cast<unsigned long long>(kDesc[idx].ohci_phys));
        return false;
    }
    const uint32_t rev = hc.ohci.rd32(kOhciRevision);
    if ((rev & 0xFFu) != 0x10u) {
        klog("[RK3588-USB2] OHCI%u @ %#llx bad revision %#x\n", idx,
             static_cast<unsigned long long>(kDesc[idx].ohci_phys), rev);
        return false;
    }

    const uint32_t saved_fi = hc.ohci.rd32(kOhciFmInterval) & 0x3FFFu;
    hc.ohci.wr32(kOhciIntDisable, kOhciIntAllMask);
    hc.ohci.wr32(kOhciCmdStatus, kOhciCmdHcr);
    bool reset_ok = false;
    for (uint32_t t = 0u; t < 200u; ++t) {
        if ((hc.ohci.rd32(kOhciCmdStatus) & kOhciCmdHcr) == 0u) {
            reset_ok = true;
            break;
        }
        kpi_IODelay(50u);
    }
    if (!reset_ok) {
        klog("[RK3588-USB2] OHCI%u HCR timeout\n", idx);
        return false;
    }

    /* 3. Pre-link all 8 static Interrupt EDs (sKip=1) into HCCA every 8 ms (125 Hz, USB 1.1 LS/FS spec). */
    OhciHcca *hcca = hc_hcca(hc);
    mem_zero(hc.arena_va, kOhciArenaBytesPerHc);
    for (uint32_t s = 0u; s < kMaxHidPerHc; ++s) {
        OhciEd *ed = hc_intr_ed(hc, s);
        ed->control = encode_ed_control(0u, 0u, false, 8u, true /* skip */);
        ed->tail_p = hc_intr_td_pa(hc, s, 0u);
        ed->head_p = hc_intr_td_pa(hc, s, 0u);
        ed->next_ed = (s + 1u < kMaxHidPerHc) ? hc_intr_ed_pa(hc, s + 1u) : 0u;
    }
    const uint32_t intr_head_pa = hc_intr_ed_pa(hc, 0u);
    for (uint32_t i = 0u; i < 32u; ++i) {
        hcca->int_table[i] = ((i & 7u) == 0u) ? intr_head_pa : 0u;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    /* Clear HcDoneHead / HcControlHeadED / HcBulkHeadED and enter USBOPERATIONAL. */
    hc.ohci.wr32(kOhciHcca, hc.arena_pa + kOffHcca);
    hc.ohci.wr32(kOhciControlHeadEd, 0u);
    hc.ohci.wr32(kOhciControlCurEd, 0u);
    hc.ohci.wr32(kOhciBulkHeadEd, 0u);
    hc.ohci.wr32(kOhciBulkCurEd, 0u);
    hc.ohci.wr32(kOhciFmInterval, encode_fm_interval(saved_fi, true));
    hc.ohci.wr32(kOhciPeriodicStart, encode_periodic_start(saved_fi));
    hc.ohci.wr32(kOhciLsThreshold, 0x0628u);
    hc.ohci.wr32(kOhciIntStatus, kOhciIntAllMask);
    hc.ohci.wr32(kOhciControl, kOhciCtrlCbsr4to1 | kOhciCtrlPle | kOhciCtrlCle | kOhciCtrlHcfsOp);

    const uint32_t rha = hc.ohci.rd32(kOhciRhDescA);
    uint8_t ndp = static_cast<uint8_t>(rha & 0xFFu);
    hc.num_ports = (ndp == 0u) ? 1u : (ndp > 2u ? 2u : ndp);
    hc.ohci.wr32(kOhciRhStatus, kOhciRhLpsc);
    for (uint32_t p = 0u; p < hc.num_ports; ++p) hc.ohci.wr32(kOhciRhPortStatus0 + p * 4u, kOhciPortPps);
    kpi_IOSleep(60u);

    const uint32_t p0 = hc.ohci.rd32(kOhciRhPortStatus0);
    hc.online = true;
    klog("[RK3588-USB2] OHCI%u (%s) @ %#llx rev=%#x ports=%u fm=%u port0=%#010x ONLINE\n", idx, kDesc[idx].name,
         static_cast<unsigned long long>(kDesc[idx].ohci_phys), rev, hc.num_ports,
         hc.ohci.rd32(kOhciFmNumber) & 0xFFFFu, p0);
    return true;
}

bool ohci_control_xfer(OhciController &hc, uint8_t dev_addr, bool low_speed, uint16_t mps0, uint8_t bmReq,
                       uint8_t bReq, uint16_t wVal, uint16_t wIdx, uint16_t wLen, uint8_t *data,
                       uint32_t *out_got, uint32_t *out_cc) noexcept {
    if (out_got) *out_got = 0u;
    if (out_cc) *out_cc = kOhciCcNotAccessed;
    if (wLen > kCtrlBufMax) return false;
    const bool is_in = (bmReq & 0x80u) != 0u;
    const uint16_t safe_mps = (mps0 >= 8u && mps0 <= 64u) ? mps0 : 8u;

    /* Drain any completed HID/previous control TDs before touching the control TD slots. */
    bool dummy_evt = false;
    hc.in_ctrl_xfer = true;
    drain_done_queue(hc, dummy_evt);

    uint8_t *setup = hc.arena_va + kOffSetupBuf;
    setup[0] = bmReq;
    setup[1] = bReq;
    setup[2] = static_cast<uint8_t>(wVal & 0xFFu);
    setup[3] = static_cast<uint8_t>(wVal >> 8);
    setup[4] = static_cast<uint8_t>(wIdx & 0xFFu);
    setup[5] = static_cast<uint8_t>(wIdx >> 8);
    setup[6] = static_cast<uint8_t>(wLen & 0xFFu);
    setup[7] = static_cast<uint8_t>(wLen >> 8);

    uint8_t *dbuf = hc.arena_va + kOffCtrlData;
    const uint32_t dbuf_pa = hc.arena_pa + kOffCtrlData;
    if (wLen > 0u) {
        if (!is_in && data)
            mem_copy(dbuf, data, wLen);
        else
            mem_zero(dbuf, wLen);
    }

    uint32_t td_count = 0u;
    OhciTd *td_setup = hc_ctrl_td(hc, td_count++);
    OhciTd *td_data = (wLen > 0u) ? hc_ctrl_td(hc, td_count++) : nullptr;
    OhciTd *td_status = hc_ctrl_td(hc, td_count++);
    const uint32_t tail_idx = td_count++;
    OhciTd *td_tail = hc_ctrl_td(hc, tail_idx);
    const uint32_t tail_pa = hc_ctrl_td_pa(hc, tail_idx);

    td_setup->control = encode_td_control(kOhciTdPidSetup, kOhciTdToggleData0, false);
    td_setup->cbp = hc.arena_pa + kOffSetupBuf;
    td_setup->be = td_setup->cbp + 7u;
    td_setup->next_td = hc_ctrl_td_pa(hc, 1u);

    if (td_data) {
        td_data->control =
            encode_td_control(is_in ? kOhciTdPidIn : kOhciTdPidOut, kOhciTdToggleData1, is_in /* rounding */);
        td_data->cbp = dbuf_pa;
        td_data->be = dbuf_pa + wLen - 1u;
        td_data->next_td = hc_ctrl_td_pa(hc, 2u);
    }

    const uint32_t status_pid = (wLen == 0u || !is_in) ? kOhciTdPidIn : kOhciTdPidOut;
    td_status->control = encode_td_control(status_pid, kOhciTdToggleData1, false);
    td_status->cbp = 0u;
    td_status->be = 0u;
    td_status->next_td = tail_pa;

    td_tail->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, false);
    td_tail->cbp = 0u;
    td_tail->be = 0u;
    td_tail->next_td = 0u;

    OhciEd *ed = hc_ctrl_ed(hc);
    ed->control = encode_ed_control(dev_addr, 0u, low_speed, safe_mps, false);
    ed->tail_p = tail_pa;
    ed->head_p = hc_ctrl_td_pa(hc, 0u);
    ed->next_ed = 0u;
    __asm__ volatile("dsb sy" ::: "memory");

    hc.ohci.wr32(kOhciControlHeadEd, hc.arena_pa + kOffCtrlEd);
    hc.ohci.wr32(kOhciControlCurEd, 0u);
    hc.ohci.wr32(kOhciCmdStatus, kOhciCmdClf);

    bool done = false;
    bool halted = false;
    for (uint32_t ms = 0u; ms < 250u; ++ms) {
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t hp = ed->head_p;
        if ((hp & 1u) != 0u) {
            halted = true;
            break;
        }
        if ((hp & ~0xFu) == tail_pa) {
            done = true;
            break;
        }
        if (ms < 5u)
            kpi_IODelay(200u);
        else
            kpi_IOSleep(1u);
    }

    /* Detach Control ED safely and wait 2 ms (1+ SOF) so all retired control TDs flush to HCCA->done_head. */
    ed->control |= (1u << 14);
    __asm__ volatile("dsb sy" ::: "memory");
    hc.ohci.wr32(kOhciControlHeadEd, 0u);
    hc.ohci.wr32(kOhciControlCurEd, 0u);
    kpi_IOSleep(2u);
    drain_done_queue(hc, dummy_evt);
    hc.in_ctrl_xfer = false;

    uint32_t cc = kOhciCcNoError;
    if (!done || halted) {
        const uint32_t cc0 = (td_setup->control >> 28) & 0xFu;
        const uint32_t cc1 = td_data ? ((td_data->control >> 28) & 0xFu) : kOhciCcNoError;
        const uint32_t cc2 = (td_status->control >> 28) & 0xFu;
        if (cc0 != kOhciCcNoError && cc0 != kOhciCcNotAccessed)
            cc = cc0;
        else if (cc1 != kOhciCcNoError && cc1 != kOhciCcNotAccessed)
            cc = cc1;
        else
            cc = cc2;
        if (out_cc) *out_cc = cc;
        return false;
    }

    if (out_cc) *out_cc = kOhciCcNoError;
    if (wLen > 0u && is_in && td_data) {
        const uint32_t got = td_bytes_transferred(wLen, td_data->cbp, td_data->be);
        if (data && got > 0u) mem_copy(data, dbuf, got);
        if (out_got) *out_got = got;
    }
    return true;
}

void disarm_hid_slot(OhciController &hc, HidSlot &h) noexcept {
    const uint32_t s = h.slot_idx;
    OhciEd *ed = hc_intr_ed(hc, s);
    ed->control |= (1u << 14); /* sKip = 1 */
    __asm__ volatile("dsb sy" ::: "memory");
    kpi_IOSleep(2u);
    ed->head_p = hc_intr_td_pa(hc, s, 0u);
    ed->tail_p = hc_intr_td_pa(hc, s, 0u);
    __asm__ volatile("dsb sy" ::: "memory");

    h.active = false;
    h.out_pending = false;
    terminate_iohid_device(h);
}

void arm_hid_slot_initial(OhciController &hc, HidSlot &h) noexcept {
    const uint32_t s = h.slot_idx;
    OhciEd *ed = hc_intr_ed(hc, s);
    ed->control = encode_ed_control(h.dev_addr, h.ep_addr & 0x0Fu, h.low_speed, h.ep_mps, true /* skip */);
    __asm__ volatile("dsb sy" ::: "memory");
    kpi_IOSleep(2u);

    h.active_td = 0u;
    h.tail_td = 1u;
    OhciTd *td0 = hc_intr_td(hc, s, 0u);
    OhciTd *td1 = hc_intr_td(hc, s, 1u);
    mem_zero(hc_intr_buf(hc, s, 0u), kHidBufStride);

    const uint32_t buf0_pa = hc_intr_buf_pa(hc, s, 0u);
    td0->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true /* rounding */);
    td0->cbp = buf0_pa;
    td0->be = buf0_pa + h.ep_mps - 1u;
    td0->next_td = hc_intr_td_pa(hc, s, 1u);

    td1->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
    td1->cbp = 0u;
    td1->be = 0u;
    td1->next_td = 0u;

    ed->head_p = hc_intr_td_pa(hc, s, 0u); /* C=0 (initial DATA0), H=0 */
    ed->tail_p = hc_intr_td_pa(hc, s, 1u);
    __asm__ volatile("dsb sy" ::: "memory");
    ed->control &= ~(1u << 14); /* clear sKip -> live in periodic schedule */
    __asm__ volatile("dsb sy" ::: "memory");
}

void handle_retired_hid_td(OhciController &hc, uint32_t s, uint32_t td_i, bool &any_event, bool from_wdh) noexcept {
    HidSlot &h = hc.hid[s];
    if (!h.active || td_i != h.active_td) return;

    OhciEd *ed = hc_intr_ed(hc, s);
    OhciTd *done_td = hc_intr_td(hc, s, td_i);
    __asm__ volatile("dsb ld" ::: "memory");
    const uint32_t cc = (done_td->control >> 28) & 0xFu;
    const uint32_t hp = ed->head_p;
    const bool halted = (hp & 1u) != 0u;

    if (!halted && (cc == kOhciCcNoError || cc == kOhciCcDataUnderrun)) {
        h.fail_count = 0u;
        ++h.report_count;
        any_event = true;
        if (!h.got_report || h.report_count == 100u || h.report_count == 1000u) {
            h.got_report = true;
            klog("[RK3588-USB2] OHCI%u addr=%u if#%u: HID reports=%u (src=%s)\n", hc.idx, h.dev_addr, h.if_num,
                 h.report_count, from_wdh ? "wdh" : "ed");
        }
        if (h.iohid_obj && h.report_bmd && h.report_kbuf) {
            const uint32_t got = td_bytes_transferred(h.ep_mps, done_td->cbp, done_td->be);
            mem_zero(h.report_kbuf, h.ep_mps);
            if (got > 0u) mem_copy(h.report_kbuf, hc_intr_buf(hc, s, td_i), got <= h.ep_mps ? got : h.ep_mps);
            (void)kpi_IOHIDDevice_handleReport(
                h.iohid_obj, reinterpret_cast<IOMemoryDescriptor *>(h.report_bmd), 0u, 0u);
        }

        /* Advance 4-TD ring: ED.HeadP already points to h.tail_td (never td_i!).
         * Arm h.tail_td with its own dedicated buffer and set new dummy tail to (tail_td + 1) & 3. */
        const uint32_t next_active = h.tail_td;
        const uint32_t next_tail = (next_active + 1u) & (kTdsPerHidSlot - 1u);
        OhciTd *td_act = hc_intr_td(hc, s, next_active);
        OhciTd *td_tail = hc_intr_td(hc, s, next_tail);
        const uint32_t tail_pa = hc_intr_td_pa(hc, s, next_tail);
        const uint32_t buf_pa = hc_intr_buf_pa(hc, s, next_active);

        mem_zero(hc_intr_buf(hc, s, next_active), kHidBufStride);
        td_tail->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
        td_tail->cbp = 0u;
        td_tail->be = 0u;
        td_tail->next_td = 0u;

        td_act->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
        td_act->cbp = buf_pa;
        td_act->be = buf_pa + h.ep_mps - 1u;
        td_act->next_td = tail_pa;
        __asm__ volatile("dsb sy" ::: "memory");
        ed->tail_p = tail_pa;
        __asm__ volatile("dsb sy" ::: "memory");
        h.active_td = static_cast<uint8_t>(next_active);
        h.tail_td = static_cast<uint8_t>(next_tail);
        return;
    }

    ++h.fail_count;
    if (h.err_logs < 6u) {
        ++h.err_logs;
        klog("[RK3588-USB2] OHCI%u addr=%u if#%u: intr err cc=%u halted=%u\n", hc.idx, h.dev_addr, h.if_num,
             cc, halted ? 1u : 0u);
    }
    if (h.fail_count >= 16u) {
        klog("[RK3588-USB2] OHCI%u addr=%u if#%u: too many intr errors; disarming\n", hc.idx, h.dev_addr,
             h.if_num);
        disarm_hid_slot(hc, h);
        return;
    }

    /* Re-arm on a strictly fresh TD pair (never reusing td_i), preserving ED toggle carry unless STALL. */
    uint32_t toggle_carry = hp & 2u;
    if (cc == kOhciCcStall && !hc.in_ctrl_xfer) {
        (void)ohci_control_xfer(hc, h.dev_addr, h.low_speed, h.dev_mps0, 0x02u, 0x01u, 0u, h.ep_addr, 0u,
                                nullptr, nullptr);
        toggle_carry = 0u; /* CLEAR_FEATURE(ENDPOINT_HALT) resets device data toggle to DATA0 */
    }
    const uint32_t next_active = (td_i + 1u) & (kTdsPerHidSlot - 1u);
    const uint32_t next_tail = (next_active + 1u) & (kTdsPerHidSlot - 1u);
    OhciTd *td_act = hc_intr_td(hc, s, next_active);
    OhciTd *td_tail = hc_intr_td(hc, s, next_tail);
    const uint32_t act_pa = hc_intr_td_pa(hc, s, next_active);
    const uint32_t tail_pa = hc_intr_td_pa(hc, s, next_tail);
    const uint32_t buf_pa = hc_intr_buf_pa(hc, s, next_active);

    mem_zero(hc_intr_buf(hc, s, next_active), kHidBufStride);
    td_tail->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
    td_tail->cbp = 0u;
    td_tail->be = 0u;
    td_tail->next_td = 0u;

    td_act->control = encode_td_control(kOhciTdPidIn, kOhciTdToggleCarry, true);
    td_act->cbp = buf_pa;
    td_act->be = buf_pa + h.ep_mps - 1u;
    td_act->next_td = tail_pa;
    __asm__ volatile("dsb sy" ::: "memory");
    ed->head_p = act_pa | toggle_carry; /* clears H (bit 0) */
    ed->tail_p = tail_pa;
    __asm__ volatile("dsb sy" ::: "memory");
    h.active_td = static_cast<uint8_t>(next_active);
    h.tail_td = static_cast<uint8_t>(next_tail);
}

/* Drain OHCI 1.0a §5.2.9 HCCA->done_head in chronological FIFO order. */
void drain_done_queue(OhciController &hc, bool &any_event) noexcept {
    if ((hc.ohci.rd32(kOhciIntStatus) & kOhciIntWdh) == 0u) return;

    OhciHcca *hcca = hc_hcca(hc);
    __asm__ volatile("dsb ld" ::: "memory");
    uint32_t cur = hcca->done_head & ~0xFu;
    hcca->done_head = 0u;
    __asm__ volatile("dsb sy" ::: "memory");
    hc.ohci.wr32(kOhciIntStatus, kOhciIntWdh);

    uint32_t batch[kMaxDoneBatch];
    uint32_t count = 0u;
    while (cur != 0u && count < kMaxDoneBatch) {
        if (cur < hc.arena_pa || cur + sizeof(OhciTd) > hc.arena_pa + kOhciArenaBytesPerHc ||
            (cur & 0xFu) != 0u) {
            break;
        }
        batch[count++] = cur;
        const auto *td = reinterpret_cast<const OhciTd *>(hc.arena_va + (cur - hc.arena_pa));
        cur = td->next_td & ~0xFu;
    }

    const uint32_t intr_base_pa = hc.arena_pa + kOffIntrTds;
    for (uint32_t i = count; i > 0u; --i) {
        const uint32_t td_pa = batch[i - 1u];
        uint32_t slot = 0u, td_i = 0u;
        if (decode_intr_td_pa(td_pa, intr_base_pa, kMaxHidPerHc, kTdsPerHidSlot, slot, td_i)) {
            handle_retired_hid_td(hc, slot, td_i, any_event, true);
        }
    }
}

/* Fallback completion check via ED.HeadP (handles completions before SOF/WDH while the 4-TD ring
 * keeps retired TDs untouched for 2+ frames so HcDoneHead never collides with active/tail TDs). */
void poll_hid_eds(OhciController &hc, bool &any_event) noexcept {
    for (uint32_t s = 0u; s < kMaxHidPerHc; ++s) {
        HidSlot &h = hc.hid[s];
        if (!h.active) continue;
        OhciEd *ed = hc_intr_ed(hc, s);
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t hp = ed->head_p;
        if ((hp & 1u) != 0u || (hp & ~0xFu) == hc_intr_td_pa(hc, s, h.tail_td)) {
            handle_retired_hid_td(hc, s, h.active_td, any_event, false);
        }
    }
}

void service_hid_output_reports(OhciController &hc) noexcept {
    for (uint32_t s = 0u; s < kMaxHidPerHc; ++s) {
        HidSlot &h = hc.hid[s];
        if (!h.active || !h.out_pending) continue;
        h.out_pending = false;
        __asm__ volatile("dmb ish" ::: "memory");
        const uint16_t wval = static_cast<uint16_t>((2u << 8) | h.out_report_id);
        uint32_t cc = 0u;
        const bool ok = ohci_control_xfer(hc, h.dev_addr, h.low_speed, h.dev_mps0, 0x21u, 0x09u, wval,
                                          h.if_num, h.out_len, h.out_report, nullptr, &cc);
        if (!h.logged_set_report) {
            h.logged_set_report = true;
            klog("[RK3588-USB2] OHCI%u addr=%u if#%u: SET_REPORT len=%u -> %s (cc=%u)\n", hc.idx, h.dev_addr,
                 h.if_num, h.out_len, ok ? "ok" : "err", cc);
        }
    }
}

/* =========================================================================
 * Device & 1-Level USB 1.1 Hub Enumeration
 * ========================================================================= */
void enumerate_hub_port(OhciController &hc, uint8_t hub_port) noexcept;

void enumerate_device(OhciController &hc, bool low_speed, uint8_t hub_port) noexcept {
    if (hc.next_addr >= 16u) return;

    uint8_t dev_desc[18] = {};
    uint32_t got = 0u, cc = 0u;
    if (!ohci_control_xfer(hc, 0u, low_speed, 8u, 0x80u, 6u, 0x0100u, 0u, 8u, dev_desc, &got, &cc) || got < 8u) {
        klog("[RK3588-USB2] OHCI%u (hubp=%u ls=%u): GET_DESC(8) failed cc=%u got=%u\n", hc.idx, hub_port,
             low_speed ? 1u : 0u, cc, got);
        return;
    }
    const uint16_t mps0 = (dev_desc[7] >= 8u && dev_desc[7] <= 64u) ? dev_desc[7] : 8u;

    const uint8_t addr = hc.next_addr++;
    if (!ohci_control_xfer(hc, 0u, low_speed, mps0, 0x00u, 5u, addr, 0u, 0u, nullptr, nullptr, &cc)) {
        klog("[RK3588-USB2] OHCI%u (hubp=%u): SET_ADDRESS(%u) failed cc=%u\n", hc.idx, hub_port, addr, cc);
        return;
    }
    kpi_IOSleep(10u);

    if (!ohci_control_xfer(hc, addr, low_speed, mps0, 0x80u, 6u, 0x0100u, 0u, 18u, dev_desc, &got, &cc) ||
        got < 18u) {
        klog("[RK3588-USB2] OHCI%u addr=%u: GET_DESC(18) failed cc=%u\n", hc.idx, addr, cc);
        return;
    }
    const uint16_t vid = static_cast<uint16_t>(dev_desc[8] | (static_cast<uint16_t>(dev_desc[9]) << 8));
    const uint16_t pid = static_cast<uint16_t>(dev_desc[10] | (static_cast<uint16_t>(dev_desc[11]) << 8));
    const uint8_t dev_cls = dev_desc[4];

    uint8_t cfg[512] = {};
    if (!ohci_control_xfer(hc, addr, low_speed, mps0, 0x80u, 6u, 0x0200u, 0u, 9u, cfg, &got, &cc) || got < 9u) {
        klog("[RK3588-USB2] OHCI%u addr=%u: GET_CFG(9) failed cc=%u\n", hc.idx, addr, cc);
        return;
    }
    uint16_t total_cfg = static_cast<uint16_t>(cfg[2] | (static_cast<uint16_t>(cfg[3]) << 8));
    if (total_cfg > sizeof(cfg)) total_cfg = sizeof(cfg);
    if (!ohci_control_xfer(hc, addr, low_speed, mps0, 0x80u, 6u, 0x0200u, 0u, total_cfg, cfg, &got, &cc) ||
        got < 9u) {
        klog("[RK3588-USB2] OHCI%u addr=%u: GET_CFG(%u) failed cc=%u\n", hc.idx, addr, total_cfg, cc);
        return;
    }
    const uint8_t cfg_val = cfg[5];
    if (!ohci_control_xfer(hc, addr, low_speed, mps0, 0x00u, 9u, cfg_val, 0u, 0u, nullptr, nullptr, &cc)) {
        klog("[RK3588-USB2] OHCI%u addr=%u: SET_CONFIG(%u) failed cc=%u\n", hc.idx, addr, cfg_val, cc);
        return;
    }

    klog("[RK3588-USB2] OHCI%u addr=%u (%s, hubp=%u): vid=%#06x pid=%#06x class=%#04x(%s) cfg=%uB\n", hc.idx,
         addr, low_speed ? "LS" : "FS", hub_port, vid, pid, dev_cls, usb::class_name(dev_cls), got);

    if (hub_port > 0u && hub_port <= kMaxHubPorts) {
        hc.hub_port_addr[hub_port - 1u] = addr;
    }

    ParsedHidInterface ifs[kMaxHidPerHc] = {};
    bool has_hub_if = false;
    const uint32_t nhid = parse_hid_interfaces(cfg, got, ifs, kMaxHidPerHc, &has_hub_if);

    if (hub_port == 0u && (dev_cls == usb::kClassHub || has_hub_if)) {
        uint8_t hdesc[9] = {};
        if (ohci_control_xfer(hc, addr, low_speed, mps0, 0xA0u, 6u, 0x2900u, 0u, 9u, hdesc, &got, &cc) &&
            got >= 7u) {
            uint8_t nports = hdesc[2];
            if (nports > kMaxHubPorts) nports = kMaxHubPorts;
            const uint32_t potg_ms = (static_cast<uint32_t>(hdesc[5]) * 2u < 50u) ? 50u : (hdesc[5] * 2u);
            hc.hub_addr = addr;
            hc.hub_nports = nports;
            hc.hub_mps0 = mps0;
            for (uint8_t p = 1u; p <= nports; ++p) {
                (void)ohci_control_xfer(hc, addr, low_speed, mps0, 0x23u, 3u, usb::kHubFeatPortPower, p, 0u,
                                        nullptr, nullptr);
            }
            kpi_IOSleep(potg_ms + 50u);
            klog("[RK3588-USB2] OHCI%u Hub addr=%u: powered %u downstream ports\n", hc.idx, addr, nports);
            for (uint8_t p = 1u; p <= nports; ++p) {
                enumerate_hub_port(hc, p);
            }
        }
        return;
    }

    for (uint32_t i = 0u; i < nhid; ++i) {
        HidSlot *h = nullptr;
        for (uint32_t s = 0u; s < kMaxHidPerHc; ++s) {
            if (!hc.hid[s].active) {
                h = &hc.hid[s];
                mem_zero(h, sizeof(*h));
                h->slot_idx = static_cast<uint8_t>(s);
                break;
            }
        }
        if (!h) break;

        h->hc_idx = hc.idx;
        h->dev_addr = addr;
        h->hub_port = hub_port;
        h->if_num = ifs[i].if_num;
        h->proto = ifs[i].proto;
        h->ep_addr = ifs[i].ep_addr;
        h->low_speed = low_speed;
        h->vid = vid;
        h->pid = pid;
        h->dev_mps0 = mps0;
        h->ep_mps = (ifs[i].ep_mps <= kHidBufStride) ? ifs[i].ep_mps : kHidBufStride;

        (void)ohci_control_xfer(hc, addr, low_speed, mps0, 0x21u, 0x0Au, 0u, h->if_num, 0u, nullptr, nullptr);

        uint16_t want_rep = ifs[i].report_desc_len;
        if (want_rep > sizeof(h->report_desc)) want_rep = sizeof(h->report_desc);
        uint32_t rep_got = 0u;
        if (ohci_control_xfer(hc, addr, low_speed, mps0, 0x81u, 6u, 0x2200u, h->if_num, want_rep, h->report_desc,
                              &rep_got) &&
            rep_got >= 16u) {
            h->report_desc_len = static_cast<uint16_t>(rep_got);
            if (h->proto == 1u) {
                (void)hid::fix_keyboard_logical_max(h->report_desc, h->report_desc_len, sizeof(h->report_desc));
            }
        } else if (h->proto == 1u) {
            (void)ohci_control_xfer(hc, addr, low_speed, mps0, 0x21u, 0x0Bu, 0u, h->if_num, 0u, nullptr, nullptr);
            mem_copy(h->report_desc, kBootKeyboardReportDesc, sizeof(kBootKeyboardReportDesc));
            h->report_desc_len = sizeof(kBootKeyboardReportDesc);
        } else if (h->proto == 2u) {
            (void)ohci_control_xfer(hc, addr, low_speed, mps0, 0x21u, 0x0Bu, 0u, h->if_num, 0u, nullptr, nullptr);
            mem_copy(h->report_desc, kBootMouseReportDesc, sizeof(kBootMouseReportDesc));
            h->report_desc_len = sizeof(kBootMouseReportDesc);
        } else {
            continue;
        }

        h->report_bmd = kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, h->ep_mps, 1u);
        if (!h->report_bmd) continue;
        h->report_kbuf = static_cast<uint8_t *>(kpi_IOBufferMemoryDescriptor_getBytesNoCopy(h->report_bmd));
        if (!h->report_kbuf || !publish_iohid_device(*h)) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(h->report_bmd));
            h->report_bmd = nullptr;
            h->report_kbuf = nullptr;
            continue;
        }
        h->active = true;
        arm_hid_slot_initial(hc, *h);
    }
}

void teardown_hub_port(OhciController &hc, uint8_t hub_port) noexcept {
    if (hub_port == 0u || hub_port > kMaxHubPorts) return;
    hc.hub_port_addr[hub_port - 1u] = 0u;
    for (uint32_t s = 0u; s < kMaxHidPerHc; ++s) {
        if (hc.hid[s].active && hc.hid[s].hub_port == hub_port) disarm_hid_slot(hc, hc.hid[s]);
    }
}

void enumerate_hub_port(OhciController &hc, uint8_t hub_port) noexcept {
    if (hc.hub_addr == 0u || hub_port == 0u || hub_port > hc.hub_nports) return;
    uint8_t st[4] = {};
    uint32_t got = 0u;
    if (!ohci_control_xfer(hc, hc.hub_addr, false, hc.hub_mps0, 0xA3u, 0u, 0u, hub_port, 4u, st, &got) || got < 4u)
        return;
    uint16_t pst = static_cast<uint16_t>(st[0] | (static_cast<uint16_t>(st[1]) << 8));
    if ((pst & usb::kHubPortStatConn) == 0u) return;

    (void)ohci_control_xfer(hc, hc.hub_addr, false, hc.hub_mps0, 0x23u, 1u, usb::kHubFeatCPortConn, hub_port, 0u,
                            nullptr, nullptr);
    (void)ohci_control_xfer(hc, hc.hub_addr, false, hc.hub_mps0, 0x23u, 3u, usb::kHubFeatPortReset, hub_port, 0u,
                            nullptr, nullptr);
    kpi_IOSleep(50u);
    for (uint32_t i = 0u; i < 15u; ++i) {
        if (!ohci_control_xfer(hc, hc.hub_addr, false, hc.hub_mps0, 0xA3u, 0u, 0u, hub_port, 4u, st, &got) ||
            got < 4u)
            return;
        pst = static_cast<uint16_t>(st[0] | (static_cast<uint16_t>(st[1]) << 8));
        if ((pst & usb::kHubPortStatReset) == 0u) break;
        kpi_IOSleep(10u);
    }
    (void)ohci_control_xfer(hc, hc.hub_addr, false, hc.hub_mps0, 0x23u, 1u, usb::kHubFeatCPortReset, hub_port, 0u,
                            nullptr, nullptr);
    kpi_IOSleep(20u);
    if ((pst & usb::kHubPortStatEnable) == 0u) return;

    const bool ls = (pst & usb::kHubPortStatLowSpeed) != 0u;
    enumerate_device(hc, ls, hub_port);
}

void teardown_root_port(OhciController &hc) noexcept {
    for (uint32_t s = 0u; s < kMaxHidPerHc; ++s) {
        if (hc.hid[s].active) disarm_hid_slot(hc, hc.hid[s]);
    }
    hc.root_enumerated = false;
    hc.hub_addr = 0u;
    hc.hub_nports = 0u;
    hc.hub_mps0 = 8u;
    hc.next_addr = 1u;
    for (uint32_t p = 0u; p < kMaxHubPorts; ++p) {
        hc.hub_port_addr[p] = 0u;
        hc.hub_port_tries[p] = 0u;
    }
}

void scan_ports(OhciController &hc) noexcept {
    const uint32_t psc = hc.ohci.rd32(kOhciRhPortStatus0);
    const bool conn = (psc & kOhciPortCcs) != 0u;
    const bool pes = (psc & kOhciPortPes) != 0u;
    const bool csc = (psc & kOhciPortCsc) != 0u;

    if (hc.root_enumerated && (!conn || !pes || csc)) {
        klog("[RK3588-USB2] OHCI%u root port %s (psc=%#010x)\n", hc.idx, conn ? "replug" : "disconnected", psc);
        hc.ohci.wr32(kOhciRhPortStatus0, kOhciPortCsc | kOhciPortPesc | kOhciPortPrsc);
        teardown_root_port(hc);
    }
    if (!conn || csc) hc.root_tries = 0u;

    if (conn && !hc.root_enumerated && hc.root_tries < kMaxPortResetTries) {
        hc.ohci.wr32(kOhciRhPortStatus0, kOhciPortCsc | kOhciPortPesc | kOhciPortPrsc);
        kpi_IOSleep(100u);

        hc.ohci.wr32(kOhciRhPortStatus0, kOhciPortPrs);
        for (uint32_t t = 0u; t < 150u; ++t) {
            const uint32_t cur = hc.ohci.rd32(kOhciRhPortStatus0);
            if ((cur & kOhciPortPrsc) != 0u || (cur & kOhciPortPrs) == 0u) break;
            kpi_IOSleep(1u);
        }
        hc.ohci.wr32(kOhciRhPortStatus0, kOhciPortPrsc | kOhciPortCsc | kOhciPortPesc);
        kpi_IOSleep(20u);

        const uint32_t post = hc.ohci.rd32(kOhciRhPortStatus0);
        if ((post & (kOhciPortCcs | kOhciPortPes)) == (kOhciPortCcs | kOhciPortPes)) {
            hc.root_enumerated = true;
            hc.root_tries = 0u;
            const bool ls = (post & kOhciPortLsda) != 0u;
            enumerate_device(hc, ls, 0u);
        } else {
            ++hc.root_tries;
            klog("[RK3588-USB2] OHCI%u root port reset left disabled (psc=%#010x try=%u)\n", hc.idx, post,
                 hc.root_tries);
        }
    }

    if (hc.root_enumerated && hc.hub_addr != 0u) {
        for (uint8_t p = 1u; p <= hc.hub_nports; ++p) {
            uint8_t st[4] = {};
            uint32_t got = 0u;
            if (!ohci_control_xfer(hc, hc.hub_addr, false, hc.hub_mps0, 0xA3u, 0u, 0u, p, 4u, st, &got) || got < 4u)
                continue;
            const uint16_t pst = static_cast<uint16_t>(st[0] | (static_cast<uint16_t>(st[1]) << 8));
            const uint16_t pchg = static_cast<uint16_t>(st[2] | (static_cast<uint16_t>(st[3]) << 8));
            const bool pconn = (pst & usb::kHubPortStatConn) != 0u;
            if (hc.hub_port_addr[p - 1u] != 0u && (!pconn || (pchg & 1u) != 0u)) {
                teardown_hub_port(hc, p);
            }
            if (!pconn) hc.hub_port_tries[p - 1u] = 0u;
            if (pconn && hc.hub_port_addr[p - 1u] == 0u && hc.hub_port_tries[p - 1u] < kMaxPortResetTries) {
                ++hc.hub_port_tries[p - 1u];
                enumerate_hub_port(hc, p);
                if (hc.hub_port_addr[p - 1u] != 0u) hc.hub_port_tries[p - 1u] = 0u;
            }
        }
    }
}

void usb2_worker_thread(void *) {
    for (uint32_t w = 0u; w < 200u && !kpi_IOService_getResourceService(); ++w) {
        kpi_IOSleep(10u);
    }
    kpi_IOSleep(250u);

    init_clocks_and_phys();
    if (!alloc_dma_arenas()) {
        klog("[RK3588-USB2] failed to allocate 32-bit OHCI DMA arena; USB 2.0 offline\n");
        kpi_IOExitThread();
        return;
    }

    bool any_online = false;
    for (uint32_t i = 0u; i < kNumOhciControllers; ++i) {
        if (init_ohci_controller(g_usb2->hc[i], static_cast<uint8_t>(i))) any_online = true;
    }
    if (!any_online) {
        klog("[RK3588-USB2] no OHCI controllers came online\n");
        kpi_IOExitThread();
        return;
    }

    uint32_t tick = 0u;
    for (;;) {
        bool any_event = false;
        for (uint32_t i = 0u; i < kNumOhciControllers; ++i) {
            OhciController &hc = g_usb2->hc[i];
            if (!hc.online) continue;
            drain_done_queue(hc, any_event);
            poll_hid_eds(hc, any_event);
            service_hid_output_reports(hc);
            if ((tick & 127u) == 0u) {
                scan_ports(hc);
            }
        }
        ++tick;
        kpi_IOSleep(any_event ? 2u : 4u);
    }
}

} // namespace

bool register_usb2() noexcept {
    if (g_usb2) return true;
    auto *st = static_cast<DriverState *>(kpi_IOMallocData(sizeof(DriverState)));
    if (!st) return false;
    mem_zero(st, sizeof(DriverState));
    g_usb2 = st;
    if (!kpi_IOCreateThread(usb2_worker_thread, nullptr)) {
        klog("[RK3588-USB2] IOCreateThread failed\n");
        return false;
    }
    return true;
}

} // namespace ravyn::rk3588_usb2
