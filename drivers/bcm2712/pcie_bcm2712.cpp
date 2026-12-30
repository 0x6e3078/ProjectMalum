/* PCIe1, the Pi 5's external PCIe connector: how Malum starts it, and what it sets on the Pi's end and on the drive once the
 * link is up. The start itself is in pcie_bringup_bcm2712.cpp, a port of OpenBSD's driver.
 *
 * The capability registers are the PCI Express Base Specification's. The controller's own two, kMiscCtrl and kPriv1LinkCap, and
 * the bits used here are named in OpenBSD's bcm2711_pcie.c and in edk2-platforms' Bcm2712Pcie.h (THIRD_PARTY_NOTICES.md). */

#include "pcie_bcm2712.hpp"
#include "malum_platform.hpp"
#include "rp1_msi.hpp"

namespace malum::pcie {

namespace {

/* What a start needs besides the controller, from the Pi 5's device tree (bcm2712-rpi-5-b.dtb): the calibration block
 * /soc@107c000000/reset-controller@119500, the reset block reset-controller@1504318, and the number that "resets" of
 * /axi/pcie@1000110000 has for the bridge. */
constexpr uint64_t kRescalPa = 0x1000119500ULL, kResetPa = 0x1001504318ULL;
constexpr size_t kRescalSize = 0x10u, kResetSize = 0x30u;
constexpr uint32_t kResetBanks = 2u; /* 24 bytes for every 32 resets */
constexpr uint32_t kBridgeReset = 43u;

constexpr uint32_t kCapRegs = 0x00acu;
constexpr uint32_t kPriv1LinkCap = 0x04dcu;
constexpr uint32_t kMiscCtrl = 0x4008u;

/* PCIe Capability structure offsets (PCIe Base Spec, relative to capability header). */
constexpr uint8_t kPciCapIdPcie = 0x10u;
constexpr uint16_t kPcieDevCap = 0x04u;
constexpr uint16_t kPcieDevCtl = 0x08u;
constexpr uint16_t kPcieLnkCtl = 0x10u;
constexpr uint32_t kDevCapMpsMask = 0x7u;
constexpr uint32_t kDevCapExtTag = 1u << 5;
constexpr uint16_t kDevCtlMpsMask = 0x7u << 5;
constexpr uint16_t kDevCtlExtTag = 1u << 8;
constexpr uint16_t kDevCtlMrrsMask = 0x7u << 12;
constexpr uint16_t kLnkCtlAspmMask = 0x3u;
/* BCM2712 RC supports up to 512 B MPS (code 2) and 512 B SCB burst (code 2 in kMiscCtrl[21:20]).
 * Default negotiated ceiling is 256 B (code 1); malum_pcie_mps=512 allows probing 512 B on
 * endpoints whose DEVCAP advertises >= 512 B. */
constexpr uint8_t kBcm2712DefaultMaxMpsCode = 1u;
constexpr uint8_t kBcm2712HardMaxMpsCode = 2u;
constexpr uint8_t kDefaultMaxMrrsCode = 2u; /* 512 B: matches the controller's 512 B max burst size */
constexpr uint32_t kPciClassNvme = 0x010802u;

void rmw(MmioRegion &r, uint32_t off, uint32_t clear, uint32_t set) noexcept {
    r.wr32(off, (r.rd32(off) & ~clear) | set);
}

bool aspm_requested() noexcept {
    uint32_t aspm_arg = 0u;
    return kpi_PE_parse_boot_argn("malum_pcie_aspm", &aspm_arg, sizeof(aspm_arg)) != 0 && aspm_arg != 0u;
}

uint16_t size_code_to_bytes(uint8_t code) noexcept {
    const uint8_t clamped = code > 5u ? 5u : code;
    return static_cast<uint16_t>(128u << clamped);
}

bool bytes_to_size_code(uint32_t bytes, uint8_t &code_out) noexcept {
    switch (bytes) {
    case 128u:
        code_out = 0u;
        return true;
    case 256u:
        code_out = 1u;
        return true;
    case 512u:
        code_out = 2u;
        return true;
    case 1024u:
        code_out = 3u;
        return true;
    case 2048u:
        code_out = 4u;
        return true;
    case 4096u:
        code_out = 5u;
        return true;
    default:
        return false;
    }
}

const char *aspm_label(uint8_t aspm) noexcept {
    switch (aspm & 0x3u) {
    case 1u:
        return "L0s";
    case 2u:
        return "L1";
    case 3u:
        return "L0s+L1";
    default:
        return "off";
    }
}

uint16_t find_ep_pcie_cap(MmioRegion &rc) noexcept {
    const uint16_t status = static_cast<uint16_t>(ep_rd32(rc, 0x04u) >> 16);
    if ((status & 0x0010u) == 0u) return 0u;
    uint8_t cap = static_cast<uint8_t>(ep_rd32(rc, 0x34u) & 0xFCu);
    for (uint32_t step = 0u; step < 48u && cap >= 0x40u; ++step) {
        const uint32_t hdr = ep_rd32(rc, cap);
        if (hdr == 0xFFFFFFFFu) return 0u;
        if ((hdr & 0xFFu) == kPciCapIdPcie) return cap;
        const uint8_t next = static_cast<uint8_t>((hdr >> 8) & 0xFCu);
        if (next == cap) return 0u;
        cap = next;
    }
    return 0u;
}

} // namespace

/* Bridge bus numbers, BAR0 assignment at PCIe address 0, and a forwarding window covering it. */
bool configure_endpoint(MmioRegion &rc) noexcept {
    rc.wr32(0x18u, 0x00010100u); /* primary 0, secondary 1, subordinate 1 */
    const uint32_t cmd = ep_rd32(rc, 0x04u);
    ep_wr32(rc, 0x04u, cmd & ~0x7u); /* decode off while sizing */
    const uint32_t bar0 = ep_rd32(rc, 0x10u);
    const bool is64 = ((bar0 >> 1) & 3u) == 2u;
    ep_wr32(rc, 0x10u, 0xffffffffu);
    uint64_t mask = ep_rd32(rc, 0x10u) & ~0xfULL;
    if (is64) {
        ep_wr32(rc, 0x14u, 0xffffffffu);
        mask |= static_cast<uint64_t>(ep_rd32(rc, 0x14u)) << 32;
    } else {
        mask |= 0xffffffff00000000ULL;
    }
    const uint64_t size = ~mask + 1u;
    if (bar0 & 1u || size == 0u || size > 0x40000000ULL) {
        klog("[PI5-PCIE] Endpoint BAR0=0x%08x size=0x%llx unsupported\n", bar0, size);
        return false;
    }
    ep_wr32(rc, 0x10u, 0u);
    if (is64) ep_wr32(rc, 0x14u, 0u);
    const uint32_t limit = static_cast<uint32_t>((size - 1u) >> 16) & 0xfff0u;
    rc.wr32(0x20u, limit << 16); /* memory base 0, limit covering BAR0 (1 MiB granularity) */
    rc.wr32(0x24u, 0x0000fff0u); /* prefetchable window off (base > limit) */
    rc.wr32(0x28u, 0u);
    rc.wr32(0x2cu, 0u);
    rc.wr32(0x1cu, 0x000000f0u); /* I/O window off */
    rmw(rc, 0x04u, 0u, 0x6u);    /* RC: memory space + bus master */
    klog("[PI5-PCIE] Endpoint BAR0 %s %llu KiB at PCIe 0x0\n", is64 ? "64-bit" : "32-bit", size >> 10);
    return true;
}

bool start_pcie1(MmioRegion &rc, uint8_t max_gen) noexcept {
    constexpr uint32_t kCalibrate = 1u, kResetBridge = 2u, kBoth = kCalibrate | kResetBridge;
    uint32_t resets = kBoth;
    (void)kpi_PE_parse_boot_argn("malum_pcie_resets", &resets, sizeof(resets));
    if (resets != kBoth)
        klog("[PI5-PCIE] malum_pcie_resets=%u: calibration %s, bridge reset %s\n", resets,
             (resets & kCalibrate) ? "on" : "off", (resets & kResetBridge) ? "on" : "off");

    MmioRegion rescal{}, reset{};
    Pcie1Blocks blocks{};
    if (resets & kCalibrate) {
        if (!rescal.map(kRescalPa, kRescalSize)) return false;
        blocks.rescal = &rescal;
    }
    if (resets & kResetBridge) {
        if (!reset.map(kResetPa, kResetSize)) return false;
        blocks.reset = &reset;
        blocks.reset_banks = kResetBanks;
        blocks.bridge_id = kBridgeReset;
    }
    if (!bring_up_pcie1_with(rc, blocks, max_gen)) return false;

    /* Without the bridge reset, the window for the drive's interrupts is still the one from before a restart, and
     * map_message_window() never takes one that is in use. Nothing sends interrupts yet. */
    if (!(resets & kResetBridge)) {
        namespace window = rp1::msi::window;
        constexpr uint32_t kWindow[] = {window::configLo, window::configHi, window::remapLo, window::remapHi};
        for (const uint32_t off : kWindow)
            rc.wr32(off, 0u);
    }
    return true;
}

bool tune_pcie1_link(MmioRegion &rc, LinkTuning &out) noexcept {
    out = {128u, 512u, false, 0u};

    const uint32_t rc_cap_hdr = rc.rd32(kCapRegs);
    const uint16_t ep_cap = find_ep_pcie_cap(rc);
    if ((rc_cap_hdr & 0xFFu) != kPciCapIdPcie || ep_cap == 0u) {
        klog("[PI5-PCIE] Tuning skipped: PCIe capability missing (rc=0x%02x ep_cap=0x%x)\n",
             rc_cap_hdr & 0xFFu, ep_cap);
        return true;
    }

    const uint32_t ep_class = ep_rd32(rc, 0x08u) >> 8;
    const uint32_t rc_devcap = rc.rd32(kCapRegs + kPcieDevCap);
    const uint32_t ep_devcap = ep_rd32(rc, ep_cap + kPcieDevCap);
    const uint8_t rc_max_mps = static_cast<uint8_t>(rc_devcap & kDevCapMpsMask);
    const uint8_t ep_max_mps = static_cast<uint8_t>(ep_devcap & kDevCapMpsMask);

    /* Topology guard: only raise MPS above 128 B on a direct NVMe endpoint (class 0x010802).
     * A PCI-to-PCI switch bridge (0x060400, e.g. Pimoroni NVMe Base Duo) must stay at 128 B
     * unless every downstream port and endpoint in the hierarchy is walked and matched. */
    uint8_t common_cap_mps = rc_max_mps < ep_max_mps ? rc_max_mps : ep_max_mps;
    if (common_cap_mps > kBcm2712HardMaxMpsCode) common_cap_mps = kBcm2712HardMaxMpsCode;
    if (ep_class != kPciClassNvme) {
        klog("[PI5-PCIE] Downstream class=0x%06x (not direct NVMe); clamping MPS to 128B\n", ep_class);
        common_cap_mps = 0u;
    }

    uint8_t target_mps =
        common_cap_mps < kBcm2712DefaultMaxMpsCode ? common_cap_mps : kBcm2712DefaultMaxMpsCode;
    uint32_t mps_arg = 0u;
    if (kpi_PE_parse_boot_argn("malum_pcie_mps", &mps_arg, sizeof(mps_arg)) != 0) {
        if (mps_arg == 128u) {
            target_mps = 0u;
        } else if (mps_arg == 256u) {
            target_mps = common_cap_mps < 1u ? common_cap_mps : 1u;
        } else if (mps_arg == 512u) {
            target_mps = common_cap_mps;
        }
    }

    /* Extended Tag Field (8-bit tags): PCIe spec requires all RCs to accept 8-bit tags as a
     * completer (BCM2712 RC supports them cleanly); gate EP DEVCTL[8] on EP DEVCAP[5] and kill switch. */
    const bool ep_exttag_sup = (ep_devcap & kDevCapExtTag) != 0u;
    uint32_t exttag_arg = 1u;
    const bool exttag_allowed =
        kpi_PE_parse_boot_argn("malum_pcie_exttag", &exttag_arg, sizeof(exttag_arg)) == 0 || exttag_arg != 0u;
    const bool target_exttag = ep_exttag_sup && exttag_allowed;

    /* MRRS: default to min(ep_cur_mrrs, 512 B) to match the controller's 512 B max burst size without
     * forcing smaller-MRRS drives upward; allow explicit override via malum_pcie_mrrs=<128..4096>. */
    const uint16_t rc_devctl_cur = rc.rd16(kCapRegs + kPcieDevCtl);
    const uint16_t ep_devctl_cur = static_cast<uint16_t>(ep_rd32(rc, ep_cap + kPcieDevCtl) & 0xFFFFu);
    const uint8_t ep_cur_mrrs = static_cast<uint8_t>((ep_devctl_cur & kDevCtlMrrsMask) >> 12);

    uint8_t target_mrrs = ep_cur_mrrs < kDefaultMaxMrrsCode ? ep_cur_mrrs : kDefaultMaxMrrsCode;
    uint32_t mrrs_arg = 0u;
    uint8_t parsed_mrrs = 0u;
    if (kpi_PE_parse_boot_argn("malum_pcie_mrrs", &mrrs_arg, sizeof(mrrs_arg)) != 0 &&
        bytes_to_size_code(mrrs_arg, parsed_mrrs)) {
        target_mrrs = parsed_mrrs;
    }
    if (target_mrrs < target_mps) target_mrrs = target_mps;

    /* Ensure BCM2712 RC RCB_MPS_MODE (bit 10), RCB_64B_MODE (bit 7), and the burst size (bits 21:20) are active even when
     * the bootloader trained the link before us. OpenBSD calls burst size 2 512 bytes, edk2 calls it 256 and 3 512:
     * malum_pcie_burst=3 is there to measure it. */
    uint32_t burst = 2u;
    if (kpi_PE_parse_boot_argn("malum_pcie_burst", &burst, sizeof(burst)) != 0) {
        if (burst != 3u) burst = 2u;
        klog("[PI5-PCIE] burst size value %u\n", burst);
    }
    rmw(rc, kMiscCtrl, 0x300000u, (burst << 20) | (1u << 10) | (1u << 7));

    /* Program DEVCTL on both RC and EP. For EP, write 0 to upper 16 bits (DEVSTA) so RW1C error bits
     * are not spuriously cleared. */
    const uint16_t rc_devctl_new =
        static_cast<uint16_t>((rc_devctl_cur & ~kDevCtlMpsMask) | (static_cast<uint16_t>(target_mps) << 5));
    rc.wr16(kCapRegs + kPcieDevCtl, rc_devctl_new);

    uint16_t ep_devctl_new =
        static_cast<uint16_t>(ep_devctl_cur & ~(kDevCtlMpsMask | kDevCtlMrrsMask | kDevCtlExtTag));
    ep_devctl_new |= static_cast<uint16_t>(static_cast<uint16_t>(target_mps) << 5);
    ep_devctl_new |= static_cast<uint16_t>(static_cast<uint16_t>(target_mrrs) << 12);
    if (target_exttag) ep_devctl_new |= kDevCtlExtTag;
    ep_wr32(rc, ep_cap + kPcieDevCtl, static_cast<uint32_t>(ep_devctl_new));
    platform::dsb_sy();

    /* Read back RC & EP DEVCTL; if either side clamped MPS lower, sync both down to min() and
     * re-read BOTH sides to verify agreement (failing closed to 128 B if mismatch persists). */
    uint16_t rc_devctl_rb = rc.rd16(kCapRegs + kPcieDevCtl);
    uint16_t ep_devctl_rb = static_cast<uint16_t>(ep_rd32(rc, ep_cap + kPcieDevCtl) & 0xFFFFu);
    uint8_t actual_rc_mps = static_cast<uint8_t>((rc_devctl_rb & kDevCtlMpsMask) >> 5);
    uint8_t actual_ep_mps = static_cast<uint8_t>((ep_devctl_rb & kDevCtlMpsMask) >> 5);
    if (actual_rc_mps != actual_ep_mps) {
        const uint8_t common_mps = actual_rc_mps < actual_ep_mps ? actual_rc_mps : actual_ep_mps;
        rc.wr16(kCapRegs + kPcieDevCtl, static_cast<uint16_t>((rc_devctl_rb & ~kDevCtlMpsMask) |
                                                              (static_cast<uint16_t>(common_mps) << 5)));
        ep_wr32(rc, ep_cap + kPcieDevCtl,
                static_cast<uint32_t>((ep_devctl_rb & ~kDevCtlMpsMask) |
                                      (static_cast<uint16_t>(common_mps) << 5)));
        platform::dsb_sy();
        rc_devctl_rb = rc.rd16(kCapRegs + kPcieDevCtl);
        ep_devctl_rb = static_cast<uint16_t>(ep_rd32(rc, ep_cap + kPcieDevCtl) & 0xFFFFu);
        actual_rc_mps = static_cast<uint8_t>((rc_devctl_rb & kDevCtlMpsMask) >> 5);
        actual_ep_mps = static_cast<uint8_t>((ep_devctl_rb & kDevCtlMpsMask) >> 5);
        if (actual_rc_mps != actual_ep_mps) {
            /* Fail closed: revert both to 128 B (code 0) and re-read both. If still mismatched,
             * refuse NVMe startup rather than publishing a bogus negotiated MPS. */
            rc.wr16(kCapRegs + kPcieDevCtl, static_cast<uint16_t>(rc_devctl_rb & ~kDevCtlMpsMask));
            ep_wr32(rc, ep_cap + kPcieDevCtl, static_cast<uint32_t>(ep_devctl_rb & ~kDevCtlMpsMask));
            platform::dsb_sy();
            rc_devctl_rb = rc.rd16(kCapRegs + kPcieDevCtl);
            ep_devctl_rb = static_cast<uint16_t>(ep_rd32(rc, ep_cap + kPcieDevCtl) & 0xFFFFu);
            actual_rc_mps = static_cast<uint8_t>((rc_devctl_rb & kDevCtlMpsMask) >> 5);
            actual_ep_mps = static_cast<uint8_t>((ep_devctl_rb & kDevCtlMpsMask) >> 5);
            if (actual_rc_mps != actual_ep_mps) {
                klog("[PI5-PCIE] FATAL: MPS mismatch persists after 128B fallback (rc=%uB ep=%uB); refusing "
                     "NVMe startup\n",
                     size_code_to_bytes(actual_rc_mps), size_code_to_bytes(actual_ep_mps));
                return false;
            }
        }
    }
    const uint8_t verified_mps = actual_rc_mps;

    /* ASPM: unless malum_pcie_aspm=1, clear ASPM advertisement in kPriv1LinkCap and clear LNKCTL[1:0]
     * on both EP and RC so random 4K I/O never pays L0s/L1 exit latency. */
    if (!aspm_requested()) {
        rmw(rc, kPriv1LinkCap, 0xc00u, 0u);
        const uint16_t ep_lnkctl = static_cast<uint16_t>(ep_rd32(rc, ep_cap + kPcieLnkCtl) & 0xFFFFu);
        if ((ep_lnkctl & kLnkCtlAspmMask) != 0u) {
            ep_wr32(rc, ep_cap + kPcieLnkCtl, static_cast<uint32_t>(ep_lnkctl & ~kLnkCtlAspmMask));
        }
        const uint16_t rc_lnkctl = rc.rd16(kCapRegs + kPcieLnkCtl);
        if ((rc_lnkctl & kLnkCtlAspmMask) != 0u) {
            rc.wr16(kCapRegs + kPcieLnkCtl, static_cast<uint16_t>(rc_lnkctl & ~kLnkCtlAspmMask));
        }
        platform::dsb_sy();
    }

    const uint8_t actual_mrrs = static_cast<uint8_t>((ep_devctl_rb & kDevCtlMrrsMask) >> 12);
    const bool actual_exttag = (ep_devctl_rb & kDevCtlExtTag) != 0u;
    const uint8_t actual_rc_aspm = static_cast<uint8_t>(rc.rd16(kCapRegs + kPcieLnkCtl) & kLnkCtlAspmMask);
    const uint8_t actual_ep_aspm = static_cast<uint8_t>(ep_rd32(rc, ep_cap + kPcieLnkCtl) & kLnkCtlAspmMask);

    out.mps_bytes = size_code_to_bytes(verified_mps);
    out.mrrs_bytes = size_code_to_bytes(actual_mrrs);
    out.ext_tag = actual_exttag;
    out.aspm = static_cast<uint8_t>(actual_rc_aspm | actual_ep_aspm);

    klog("[PI5-PCIE] Tuned: MPS=%uB (rc=%uB ep=%uB rc_cap=%uB ep_cap=%uB) MRRS=%uB ExtTag=%u (ep_cap=%u) "
         "ASPM=%s\n",
         out.mps_bytes, size_code_to_bytes(actual_rc_mps), size_code_to_bytes(actual_ep_mps),
         size_code_to_bytes(rc_max_mps), size_code_to_bytes(ep_max_mps), out.mrrs_bytes,
         out.ext_tag ? 1u : 0u, ep_exttag_sup ? 1u : 0u, aspm_label(out.aspm));
    return true;
}

} // namespace malum::pcie
