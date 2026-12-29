// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* BCM2712 HDMI0/HDMI1 KMS modesetting engine (spec: HDMI_ENGINE_SPEC.md).
 *
 * Freestanding C++20: no libc, no exceptions, no RTTI, no heap, no floating
 * point. Every entry point is noexcept. All pure math lives in
 * hdmi_kms_calc.hpp; all hardware access goes through the section-2 helpers
 * (MmioRegion, kpi_*, mbox::*). */

#include "display_hdr.hpp"
#include "hdmi_kms_calc.hpp"
#include "hdmi_kms_bcm2712.hpp"
#include "vc_mailbox.hpp"
#include "display_edid.hpp"
#include "vma2_kpi.hpp"

namespace malum::hdmi_kms {

/* ================================================================== */
/* Hardware map (spec 4). Physical addresses are 40-bit SoC addresses  */
/* in the high peripheral window (0x10_xxxx_xxxx).                    */
/* ================================================================== */

/* Shared blocks (spec 4.1). */
constexpr uint64_t kHvsPhys = 0x107C580000ULL;      /* HVS registers + list memory */
constexpr size_t kHvsBytes = 0x1A000;               /* registers from 0; list memory at 0x4000 */
constexpr uint64_t kHdSharedPhys = 0x107C720000ULL; /* HD shared block */
constexpr size_t kHdSharedBytes = 0x100;
constexpr uint64_t kDvpCtlrPhys = 0x107C700000ULL; /* DVP clock-gate / reset controller */
constexpr size_t kDvpCtlrBytes = 0x10;

/* Per-port blocks (spec 4.2). Every HDMI1 base is the HDMI0 base + 0x5000,
 * except the CSC (+0x80) and the PixelValve (+0x1000). */
constexpr uint64_t kPort0CorePhys = 0x107C701400ULL;      /* HDMI core, 0x300 bytes */
constexpr uint64_t kPort0DvpPhys = 0x107C701000ULL;       /* per-port DVP glue, 0x200 bytes */
constexpr uint64_t kPort0PhyPhys = 0x107C701D00ULL;       /* TX PHY, 0x300 bytes */
constexpr uint64_t kPort0RateMgrPhys = 0x107C702000ULL;   /* rate manager, 0x80 bytes */
constexpr uint64_t kPort0PacketRamPhys = 0x107C703800ULL; /* packet RAM, 0x200 bytes */
constexpr uint64_t kPort0CscPhys = 0x107C700100ULL;       /* CSC, 0x80 bytes */
constexpr uint64_t kPort0PvPhys = 0x107C410000ULL;        /* PixelValve, 0x100 bytes */
constexpr uint64_t kPortStride = 0x5000ULL;               /* HDMI1 = HDMI0 + 0x5000 (spec 4.2) */
constexpr uint64_t kCscPortStride = 0x80ULL;
constexpr uint64_t kPvPortStride = 0x1000ULL;

/* Per-port constants (spec 4.2). */
constexpr uint32_t kVidCtlOffPort0 = 0x044;   /* HDMI0 video control in the HD shared block */
constexpr uint32_t kVidCtlPortStride = 0x004; /* HDMI1 video control offset = +4 */
constexpr uint32_t kResetBitPort0 = 1u;       /* DVP reset bit index, port 0 (port 1 = +1) */
constexpr uint32_t kGateBitPort0 = 3u;        /* DVP 108 MHz clock-gate bit index, port 0 */

/* ================================================================== */
/* Register offsets, grouped by block.                                 */
/* ================================================================== */

/* HD shared block (spec 5.1). */
constexpr uint32_t kHdDvpControl = 0x000; /* written as 0 during mode set, shared by both ports */

/* DVP clock-gate / reset controller (spec 5.2). */
constexpr uint32_t kDvpCtlrSoftwareReset = 0x004; /* bit 1 = HDMI0 block reset, bit 2 = HDMI1 */
constexpr uint32_t kDvpCtlrClockGate = 0x008;     /* bit 3/4 = 108 MHz clock gate; 1 gates OFF */

/* Per-port DVP block (spec 5.3). */
constexpr uint32_t kDvpClockStop = 0x0BC;          /* bit 1 = stop pixel clock into HDMI core */
constexpr uint32_t kDvpVecInterfaceConfig = 0x0F0; /* write 0 */
constexpr uint32_t kDvpVecInterfaceXbar = 0x0F4;   /* write 0x00354021, RGB component routing */

/* HDMI core, per port (spec 5.4). */
constexpr uint32_t kCoreFifoControl =
    0x07C; /* bit 14 recenter done (RO); bit 6 recenter request; bit 0 master */
constexpr uint32_t kCoreFifoWritableMask = 0x0000EFFFu;
constexpr uint32_t kCorePacketRamConfig = 0x0C4; /* bit 16 packet RAM enable; bits 0..15 per-slot enable */
constexpr uint32_t kCorePacketRamStatus = 0x0CC; /* bit n = slot n active in the transmitter */
constexpr uint32_t kCoreSchedulerControl =
    0x0E8; /* bit 15 manual format; bit 5 ignore vsync predictions; bit 1 HDMI mode active (RO); bit 0 select HDMI */
constexpr uint32_t kCoreHorza = 0x0EC;
constexpr uint32_t kCoreHorzb = 0x0F0;
constexpr uint32_t kCoreVerta0 = 0x0F4;
constexpr uint32_t kCoreVertb0 = 0x0F8;
constexpr uint32_t kCoreVerta1 = 0x100;
constexpr uint32_t kCoreVertb1 = 0x104;
constexpr uint32_t kCoreMiscControl = 0x114;      /* bits 3:0 = pixel repetition - 1 */
constexpr uint32_t kCoreDeepColorConfig1 = 0x18C; /* bits 10:8 initial pack phase; bits 3:0 depth code */
constexpr uint32_t kCoreGcpConfig = 0x194;        /* bit 31 send General Control Packets */
constexpr uint32_t kCoreGcpWord1 = 0x198;         /* bits 15:8 subpacket byte 1; bits 7:0 byte 0 */
constexpr uint32_t kCoreScramblerControl = 0x1E4; /* bit 0 TMDS scrambling enable */

/* TX PHY, per port (spec 5.5). Run values (0x2036, 0x09/0x10, 0x1CF, 0x7F) are
 * calc::kPhy* / kPhyResetRun below; only the offsets live here. */
constexpr uint32_t kPhyResetControl = 0x000; /* 0 = everything in reset */
constexpr uint32_t kPhyResetRun = 0x7Fu;     /* lanes and PHY out of reset */
constexpr uint32_t kPhyPowerUpControl =
    0x004; /* bit 8 bandgap, 7 LDO, 6 bias, 3 clock-lane TX, 2:0 data-lane TX */
constexpr uint32_t kPhyLane0Drive = 0x008;
constexpr uint32_t kPhyLane1Drive = 0x00C;
constexpr uint32_t kPhyLane2Drive = 0x010;
constexpr uint32_t kPhyClockLaneDrive = 0x014;
constexpr uint32_t kPhyPllReference = 0x01C; /* bit 13 CMOS reference select; bits 9:0 MHz */
constexpr uint32_t kPhyPostDivider =
    0x028; /* bit 4 bypass; bits 3:2 clock-0 source select; bits 1:0 K divider */
constexpr uint32_t kPhyVcoDivider = 0x02C;      /* bit 10 divider enable; bits 9:0 VCO divider */
constexpr uint32_t kPhyPllConfig = 0x044;       /* write 0 (pre-divider 0) */
constexpr uint32_t kPhyTmdsWordSelect = 0x054;  /* 0 below 340 MHz, 3 at or above */
constexpr uint32_t kPhyPllTuningFirst = 0x060;  /* nine consecutive PLL tuning words, 0x060..0x080 */
constexpr uint32_t kPhyPllResetControl = 0x190; /* bit 0 PLL reset-bar (0 = held in reset) */
constexpr uint32_t kPhyPllPowerUp = 0x194;      /* bit 0 PLL powered */

/* Rate manager, per port (spec 5.6). */
constexpr uint32_t kRateMgrOffset = 0x018; /* bit 31 offset-only mode; bits 30:0 offset (9.22) */
constexpr uint32_t kRateMgrOffsetOnlyBit = 0x80000000u;

/* Packet RAM, per port (spec 5.7). Slots are 0x24 bytes (9 words) apart; the AVI
 * InfoFrame uses slot 2 (InfoFrame type 0x82 minus 0x80), at packet-RAM offset
 * 0x48 -- see calc::kAviSlotOffset and calc::kPacketSlotBytes. */

/* CSC, per port (spec 5.8). */
constexpr uint32_t kCscControlReg = 0x000; /* bit 2 CSC enable; bits 1:0 mode (3 = custom matrix) */
constexpr uint32_t kCscRow1Coeffs12 = 0x004;
constexpr uint32_t kCscRow1Coeffs34 = 0x008;
constexpr uint32_t kCscRow2Coeffs12 = 0x00C;
constexpr uint32_t kCscRow2Coeffs34 = 0x010;
constexpr uint32_t kCscRow3Coeffs12 = 0x014;
constexpr uint32_t kCscRow3Coeffs34 = 0x018;
constexpr uint32_t kCscChannelControlReg = 0x02C; /* write 0 */

/* PixelValve, per port (spec 5.9). */
constexpr uint32_t kPvControl = 0x000;  /* bit 0 enable; bit 1 FIFO clear */
constexpr uint32_t kPvVControl = 0x004; /* bit 29 odd-timing; bit 1 continuous; bit 0 video enable */
constexpr uint32_t kPvEvenFieldVsyncDelay = 0x008; /* write 0 */
constexpr uint32_t kPvHoriza = 0x00C;
constexpr uint32_t kPvHorzb = 0x010;
constexpr uint32_t kPvVertra = 0x014;
constexpr uint32_t kPvVertb = 0x018;
constexpr uint32_t kPvMuxConfig = 0x034;       /* bits 5:2 RGB pixel mux mode; 8 = no swap */
constexpr uint32_t kPvPipeInitControl = 0x094; /* bits 11:8 init width, 7:4 init idle, bit 0 enable */

/* HVS global registers (spec 5.10). Version and global-control offsets and the
 * enabled value live in calc::kHvs* (used by both this file and the tests). */
constexpr uint32_t kHvsArbiterPrioC0 = 0x0B8; /* bus arbiter priority map 0, C0 (map 1 = +4) */
constexpr uint32_t kHvsArbiterPrioD0 = 0x038; /* bus arbiter priority map 0, D0 (map 1 = +4) */
constexpr uint32_t kHvsChannelResetBit = 1u << 30;
constexpr uint32_t kHvsChannelEnableBit = 1u << 31;

/* SCDC (spec 6.5): register 0x20 = TMDS configuration. */
constexpr uint8_t kScdcTmdsConfigReg = 0x20;

/* Boot-arg name (spec 8). */
constexpr const char *kPi5KmsBootArg = "pi5_kms";

/* Time budgets, in the units the spec gives them. */
constexpr uint32_t kDisableVideoPollMs = 5u; /* spec 9 step 2 */
constexpr uint32_t kDisableDrainMs = 20u;    /* spec 9 step 3: drain the PV-to-HDMI FIFO */
constexpr uint32_t kDisableBlankMs = 2u;     /* spec 9 step 6 */
constexpr uint32_t kResetPulseUs = 10u;      /* spec 10.2 step 5 and 11.2 step 14 */
constexpr uint32_t kPllLockMs = 2u;          /* spec 11.2 step 15 */
constexpr uint32_t kSchedulerPollMs = 200u;  /* spec 10.2 step 32 */
constexpr uint32_t kAviSlotPollMs = 50u;     /* spec 11.4 steps 1 and 3 */
constexpr uint32_t kScdcRetryMs = 20u;       /* spec 11.5 */
constexpr uint32_t kScdcRetryCount = 5u;     /* spec 11.5 */
constexpr uint32_t kScdcLiveMs = 15u;        /* spec 10.2 step 34 */
constexpr uint32_t kRecenterSleepMs = 2u;    /* spec 11.7 step 3 */
constexpr uint32_t kRecenterPollMs = 10u;    /* spec 11.7 step 5 */
constexpr uint32_t kPollSleepMs = 1u;        /* spec 11.1 */

/* ================================================================== */
/* Module state (spec 7). All zero/false at load; nothing else persists */
/* between calls.                                                      */
/* ================================================================== */

struct PortRegions {
    MmioRegion hdmi_core;
    MmioRegion dvp;
    MmioRegion tx_phy;
    MmioRegion rate_mgr;
    MmioRegion packet_ram;
    MmioRegion csc;
    MmioRegion pixel_valve;
};

static MmioRegion g_shared_hvs;       /* HVS registers + list memory (spec 4.1) */
static MmioRegion g_shared_hd;        /* HD shared block (spec 4.1) */
static MmioRegion g_shared_dvp_ctlr;  /* DVP clock-gate / reset controller (spec 4.1) */
static PortRegions g_port_regions[2]; /* the seven per-port regions of each port */
static bool g_port_mapped[2];         /* true once all seven regions of a port mapped */
static uint8_t g_hvs_id;              /* cached HVS id; 0 = unknown, retried (spec 4.3) */
static uint32_t g_pixel_clk[2];       /* P[port]: recorded pixel clock per port (spec 6.6) */
static bool g_scdc_on[2];             /* true after set_mode enabled sink scrambling */
static bool g_hvs_global_done;        /* true after the one-time HVS setup ran (spec 11.6) */
static IOLock *g_lock;                /* internal sleepable mutex (spec 14) */

/* ================================================================== */
/* Small internal helpers.                                             */
/* ================================================================== */

/* Spec 14: allocate the mutex on the first is_supported() call; boot code is
 * single-threaded there. If the allocation fails the engine simply runs
 * unguarded -- the register sequence itself does not change. */
static void ensure_lock() noexcept {
    if (g_lock == nullptr) g_lock = kpi_IOLockAlloc();
}
static inline void lock_engine() noexcept {
    if (g_lock != nullptr) kpi_IOLockLock(g_lock);
}
static inline void unlock_engine() noexcept {
    if (g_lock != nullptr) kpi_IOLockUnlock(g_lock);
}

/* Full-system memory barrier (spec 10.2 step 11): the display-list words must be
 * visible to the HVS before the list head pointer is armed. */
static void full_system_barrier() noexcept {
    __asm__ volatile("dsb sy" ::: "memory");
}

/* Read-modify-write of one register in a single access (spec 5: "RMW"): clear, then set. A field is written with
 * its whole mask in clear_bits and its new value in set_bits. */
static void rmw(const MmioRegion &region, uint32_t off, uint32_t set_bits, uint32_t clear_bits) noexcept {
    region.wr32(off, (region.rd32(off) & ~clear_bits) | set_bits);
}

/* Spec 11.1: poll a register field. Up to max_ms + 1 iterations: read, compare
 * the masked value, sleep 1 ms between checks. Every caller ignores the result:
 * timeouts are never fatal (quirk 10). */
static bool poll_reg(const MmioRegion &region, uint32_t off, uint32_t mask, uint32_t expected,
                     uint32_t max_ms) noexcept {
    for (uint32_t i = 0; i <= max_ms; ++i) {
        if ((region.rd32(off) & mask) == expected) return true;
        if (i < max_ms) kpi_IOSleep(kPollSleepMs);
    }
    return false;
}

/* Spec 4.3: re-mapping a region that already succeeded is harmless. */
static bool map_if_absent(MmioRegion &region, uint64_t phys, size_t size) noexcept {
    if (region.valid()) return true;
    return region.map(phys, size);
}

/* Spec 4.3: shared mappings are created together, in this order: HVS first (then
 * its version register is read and the low 8 bits cached as the HVS id, a read
 * of 0 retried on the next call), then the HD block, then the DVP controller. */
static bool ensure_shared_mapped() noexcept {
    bool ok = true;
    if (!g_shared_hvs.valid()) ok = g_shared_hvs.map(kHvsPhys, kHvsBytes);
    if (ok && g_hvs_id == 0u) {
        const uint32_t id = g_shared_hvs.rd32(calc::kHvsVersionOffset) & 0xFFu;
        if (id != 0u) g_hvs_id = static_cast<uint8_t>(id); /* cache only a non-zero id */
    }
    if (ok && !g_shared_hd.valid()) ok = g_shared_hd.map(kHdSharedPhys, kHdSharedBytes);
    if (ok && !g_shared_dvp_ctlr.valid()) ok = g_shared_dvp_ctlr.map(kDvpCtlrPhys, kDvpCtlrBytes);
    return ok;
}

/* Spec 4.3: the seven per-port regions of one port are mapped as a group the
 * first time that port is used, and need the shared group first. If any map
 * fails the port is "not mapped" and the operation fails; a later call retries
 * (re-mapping a region that already succeeded is harmless). */
static bool ensure_port_mapped(uint32_t port) noexcept {
    if (g_port_mapped[port]) return true;
    if (!ensure_shared_mapped()) return false;
    const uint64_t stride = port * kPortStride; /* HDMI1 bases are HDMI0 bases + 0x5000 */
    bool ok = map_if_absent(g_port_regions[port].hdmi_core, kPort0CorePhys + stride, 0x300);
    ok = map_if_absent(g_port_regions[port].dvp, kPort0DvpPhys + stride, 0x200) && ok;
    ok = map_if_absent(g_port_regions[port].tx_phy, kPort0PhyPhys + stride, 0x300) && ok;
    ok = map_if_absent(g_port_regions[port].rate_mgr, kPort0RateMgrPhys + stride, 0x80) && ok;
    ok = map_if_absent(g_port_regions[port].packet_ram, kPort0PacketRamPhys + stride, 0x200) && ok;
    ok = map_if_absent(g_port_regions[port].csc, kPort0CscPhys + port * kCscPortStride, 0x80) && ok;
    ok = map_if_absent(g_port_regions[port].pixel_valve, kPort0PvPhys + port * kPvPortStride, 0x100) && ok;
    if (ok) g_port_mapped[port] = true;
    return ok;
}

/* Spec 8, steps 1-2. The boot-arg is re-read every call (acceptable). No
 * hardware writes: the only side effects are mappings and the id cache. */
static bool supported_locked() noexcept {
    uint32_t pi5_kms = 1u; /* starts at 1; absent boot-arg leaves it untouched */
    kpi_PE_parse_boot_argn(kPi5KmsBootArg, &pi5_kms, static_cast<int>(sizeof(pi5_kms)));
    if (pi5_kms == 0u) return false;
    if (!ensure_shared_mapped()) return false;
    const uint32_t id = g_hvs_id;
    return id == calc::kHvsIdC0 || id == calc::kHvsIdD0;
}

/* ================================================================== */
/* is_supported() (spec 8).                                            */
/* ================================================================== */

bool is_supported() noexcept {
    ensure_lock();
    lock_engine();
    const bool ok = supported_locked();
    unlock_engine();
    return ok;
}

/* ================================================================== */
/* Helper procedures (spec 11).                                        */
/* ================================================================== */

/* Spec 11.3: PHY power-down. Three plain writes, in order. */
static void phy_power_down(const MmioRegion &phy) noexcept {
    phy.wr32(kPhyResetControl, 0u);                      /* everything in reset */
    phy.wr32(kPhyPowerUpControl, 0u);                    /* unpowered */
    phy.wr32(kPhyPostDivider, calc::kPhyPostDividerOff); /* bypass */
}

/* Spec 11.2: PHY init from the pixel clock (the TMDS character rate equals the
 * pixel clock, spec 3). Produces out.vco_div and out.rm_offset. Lock status is
 * not polled. */
static void phy_init(const MmioRegion &phy, const MmioRegion &rate_mgr, uint32_t pclk_hz,
                     uint32_t &out_vco_div, uint32_t &out_rm_offset) noexcept {
    const calc::VcoPlan plan = calc::vco_plan(pclk_hz);   /* spec 6.2 */
    const uint32_t offset = calc::rm_offset(plan.vco_hz); /* spec 6.3 */
    out_vco_div = static_cast<uint32_t>(plan.d);
    out_rm_offset = offset;

    phy_power_down(phy);              /* step 2 */
    for (uint32_t i = 0; i < 9u; ++i) /* step 3: nine PLL tuning words, 0x060..0x080 */
        phy.wr32(kPhyPllTuningFirst + 4u * i, calc::kPllTuningWords[i]);
    phy.wr32(kPhyPllReference, calc::kPhyReferenceClock); /* step 4: CMOS, 54 MHz */
    phy.wr32(kPhyResetControl, kPhyResetRun);             /* step 5: lanes and PHY out of reset */
    /* Step 6: rate-manager offset, offset-only mode set. */
    rate_mgr.wr32(kRateMgrOffset, kRateMgrOffsetOnlyBit | (offset & 0x7FFFFFFFu));
    /* Step 7: VCO divider, enable bit plus the 10-bit divider. */
    phy.wr32(kPhyVcoDivider, calc::kPhyVcoDividerEnable | static_cast<uint32_t>(plan.d & 0x3FFu));
    phy.wr32(kPhyPllConfig, 0u);                             /* step 8: pre-divider 0 */
    phy.wr32(kPhyPostDivider, calc::kPhyPostDividerRun);     /* step 9: clock-0 select 2, K = 1 */
    const calc::LaneDrive drive = calc::lane_drive(pclk_hz); /* step 10 (spec 6.4) */
    phy.wr32(kPhyLane0Drive, drive.data);
    phy.wr32(kPhyLane1Drive, drive.data);
    phy.wr32(kPhyLane2Drive, drive.data);
    phy.wr32(kPhyClockLaneDrive, drive.clock);
    phy.wr32(kPhyTmdsWordSelect, calc::tmds_word_select(pclk_hz)); /* step 11 (spec 6.5) */
    phy.wr32(kPhyPowerUpControl, calc::kPhyPowerUpRun);            /* step 12 */
    phy.wr32(kPhyPllPowerUp, 0x1u);                                /* step 13: PLL powered */
    /* Step 14: pulse the PLL reset. */
    const uint32_t q = phy.rd32(kPhyPllResetControl);
    phy.wr32(kPhyPllResetControl, q & ~1u);
    udelay(kResetPulseUs);
    phy.wr32(kPhyPllResetControl, q | 1u);
    kpi_IOSleep(kPllLockMs); /* step 15: PLL lock */
}

/* Spec 11.5: reliable SCDC write. Up to 5 attempts; sleep 20 ms after each
 * failed one (five failures take about 100 ms), then return false. */
static bool scdc_write_reliable(uint32_t port, uint8_t value) noexcept {
    for (uint32_t attempt = 0; attempt < kScdcRetryCount; ++attempt) {
        if (mbox::scdc_write(port, kScdcTmdsConfigReg, value)) return true;
        kpi_IOSleep(kScdcRetryMs);
    }
    return false;
}

/* Spec 11.6: one-time HVS global setup, run on the first set_mode of a boot
 * only (quirk 8). */
static void hvs_global_setup(const MmioRegion &hvs, bool d0) noexcept {
    /* Step 1: global control. If the firmware already enabled the HVS, leave the
     * register alone; otherwise write enable + 8 prefetch lines + 15 requests. */
    if ((hvs.rd32(calc::kHvsGlobalControlOffset) & kHvsChannelEnableBit) == 0u)
        hvs.wr32(calc::kHvsGlobalControlOffset, calc::kHvsGlobalControlValue);
    /* Step 2: maximum bus arbiter priority, map 0 then map 1. Offsets are per
     * stepping (spec 5.10). */
    const uint32_t prio_off = d0 ? kHvsArbiterPrioD0 : kHvsArbiterPrioC0;
    hvs.wr32(prio_off, 0xFFFFFFFFu);
    hvs.wr32(prio_off + 4u, 0xFFFFFFFFu);
    /* Step 3: COB windows -- 4-line, 3840-pixel allocations per channel with
     * 16-unit guard gaps, using the per-stepping COB offsets, written in this
     * order: channel 2, channel 1, channel 0 (spec 11.6). */
    hvs.wr32(calc::hvs_channel_offsets(d0, 2u).cob_window, calc::kCobWindowChannel2); /* base 0, top 3840 */
    hvs.wr32(calc::hvs_channel_offsets(d0, 1u).cob_window,
             calc::kCobWindowChannel1); /* base 3856, top 19200 */
    hvs.wr32(calc::hvs_channel_offsets(d0, 0u).cob_window,
             calc::kCobWindowChannel0); /* base 19216, top 34560 */
    g_hvs_global_done = true;
}

/* Spec 11.4: AVI InfoFrame write. Quiesce the AVI slot, write all nine words
 * (words 6..8 are zero), re-arm the slot. Poll timeouts are ignored. */
static void write_avi_infoframe(const MmioRegion &core, const MmioRegion &packet_ram, uint32_t vic,
                                uint32_t width, uint32_t height, bool bt2020) noexcept {
    const uint32_t slot_bit = 1u << calc::kAviSlotNumber; /* slot 2 */
    rmw(core, kCorePacketRamConfig, 0u, slot_bit);        /* step 1: disable the slot */
    poll_reg(core, kCorePacketRamStatus, slot_bit, 0u, kAviSlotPollMs);
    const calc::AviInfoFrame frame = calc::avi_infoframe(vic, width, height, bt2020); /* spec 6.10 */
    for (uint32_t i = 0; i < 9u; ++i) /* step 2: all nine words of the slot, always */
        packet_ram.wr32(calc::kAviSlotOffset + 4u * i, frame.slot_words[i]);
    rmw(core, kCorePacketRamConfig, slot_bit, 0u); /* step 3: re-enable the slot */
    poll_reg(core, kCorePacketRamStatus, slot_bit, slot_bit, kAviSlotPollMs);
}

static void write_hdr_infoframe(const MmioRegion &core, const MmioRegion &packet_ram,
                                uint8_t hdr_peak) noexcept {
    const uint32_t slot_bit = 1u << calc::kHdrSlotNumber; /* slot 7 */
    rmw(core, kCorePacketRamConfig, 0u, slot_bit);
    poll_reg(core, kCorePacketRamStatus, slot_bit, 0u, kAviSlotPollMs);
    if (!hdr_peak) return; /* SDR: leave DRM InfoFrame slot disabled */
    const auto frame = display::hdr::infoframe(hdr_peak);
    for (uint32_t i = 0; i < 9u; ++i)
        packet_ram.wr32(calc::kHdrSlotOffset + 4u * i, frame.words[i]);
    rmw(core, kCorePacketRamConfig, slot_bit, 0u);
    poll_reg(core, kCorePacketRamStatus, slot_bit, slot_bit, kAviSlotPollMs);
}

/* Spec 11.7: recenter the HDMI output FIFO. F = FIFO control AND the writable
 * mask; toggle the recenter request twice with a 2 ms sleep between the pairs;
 * then poll recenter-done. The final poll timeout is ignored. */
static void fifo_recenter(const MmioRegion &core) noexcept {
    const uint32_t f = core.rd32(kCoreFifoControl) & kCoreFifoWritableMask; /* step 1 */
    core.wr32(kCoreFifoControl, f & ~(1u << 6));                            /* step 2: request clear */
    core.wr32(kCoreFifoControl, f | (1u << 6));                             /* step 2: request set */
    kpi_IOSleep(kRecenterSleepMs);                                          /* step 3 */
    core.wr32(kCoreFifoControl, f & ~(1u << 6));                            /* step 4: request clear again */
    core.wr32(kCoreFifoControl, f | (1u << 6));                             /* step 4: request set again */
    poll_reg(core, kCoreFifoControl, 1u << 14, 1u << 14, kRecenterPollMs);  /* step 5 */
}

/* Spec 4.2: offset of this port's video-control register in the HD block. */
static inline uint32_t vid_ctl_offset(uint32_t port) noexcept {
    return kVidCtlOffPort0 + port * kVidCtlPortStride;
}

/* Copy the caller's timing into the calc engine's own POD (same fields). */
static calc::Timing to_calc_timing(const mbox::EdidTiming &e) noexcept {
    calc::Timing t;
    t.width = e.width;
    t.height = e.height;
    t.h_blank = e.h_blank;
    t.h_fp = e.h_fp;
    t.h_sw = e.h_sw;
    t.v_blank = e.v_blank;
    t.v_fp = e.v_fp;
    t.v_sw = e.v_sw;
    t.pclk_hz = e.pclk_hz;
    t.refresh_mhz = e.refresh_mhz;
    t.flags = e.flags;
    t.vic = e.vic;
    t.hdr_peak = e.hdr_peak;
    t.ten_bits = e.ten_bits;
    return t;
}

/* ================================================================== */
/* disable_port() (spec 9).                                            */
/* ================================================================== */

/* The spec-9 sequence. Runs in full even on a port that was never enabled:
 * every step is then harmless. The caller has already established that the
 * port is supported and mapped. `ch = port`: the HVS channel index always
 * equals the port number (spec 1). */
static void disable_port_sequence(uint32_t port) noexcept {
    const PortRegions &pr = g_port_regions[port];
    const bool d0 = (static_cast<uint32_t>(g_hvs_id) == calc::kHvsIdD0);
    const calc::HvsChannelOffsets hvs_off = calc::hvs_channel_offsets(d0, port);

    /* Step 1: stop PixelValve video. */
    rmw(pr.pixel_valve, kPvVControl, 0u, 1u);
    /* Step 2: poll until the video enable reads 0. A timeout is not an error. */
    poll_reg(pr.pixel_valve, kPvVControl, 1u, 0u, kDisableVideoPollMs);
    /* Step 3: sleep so the PixelValve-to-HDMI FIFO drains. */
    kpi_IOSleep(kDisableDrainMs);
    /* Step 4: stop packets. Plain write: RAM stays enabled, every slot is
     * disabled, including any audio slot. */
    pr.hdmi_core.wr32(kCorePacketRamConfig, 0x00010000u);
    /* Step 5: blank the video path. Bit 31 is NEVER cleared here (erratum,
     * spec 5.1): clearing it locks up the SoC. */
    rmw(g_shared_hd, vid_ctl_offset(port), calc::kVidClrRgb | calc::kVidBlankPixel, 0u);
    /* Step 6 */
    kpi_IOSleep(kDisableBlankMs);
    /* Step 7: disable the PixelValve. Two separate RMW writes, in this order. */
    rmw(pr.pixel_valve, kPvControl, 0u, 1u);
    rmw(pr.pixel_valve, kPvControl, 1u << 1, 0u);
    /* Step 8: stop the HVS channel, only if control 0 bit 31 currently reads 1.
     * If the channel is not enabled, skip both writes. */
    if ((g_shared_hvs.rd32(hvs_off.control0) & kHvsChannelEnableBit) != 0u) {
        rmw(g_shared_hvs, hvs_off.control0, kHvsChannelResetBit, 0u);  /* assert reset */
        rmw(g_shared_hvs, hvs_off.control0, 0u, kHvsChannelEnableBit); /* clear enable */
    }
    /* Step 9: power down the PHY. */
    phy_power_down(pr.tx_phy);
    /* Step 10: stop scrambling at the source. */
    rmw(pr.hdmi_core, kCoreScramblerControl, 0u, 1u);
    /* Step 11: SCDC disable -- a single attempt, made only if this engine
     * enabled scrambling (quirk 4). The result is ignored. */
    if (g_scdc_on[port]) {
        mbox::scdc_write(port, kScdcTmdsConfigReg, calc::kScdcDisableByte);
        g_scdc_on[port] = false;
    }
    /* Step 12: this port no longer drives a pixel clock (quirk 11). */
    g_pixel_clk[port] = 0u;
    /* Never touched here: firmware clocks, DVP reset/clock gate, CSC, HVS list
     * memory and HVS global registers (spec 9). */
}

void disable_port(uint32_t port) noexcept {
    ensure_lock();
    lock_engine();
    if (supported_locked() && port < 2u && ensure_port_mapped(port)) disable_port_sequence(port);
    unlock_engine();
}

/* ================================================================== */
/* set_mode() (spec 10).                                               */
/* ================================================================== */

/* The spec-10.2 hardware sequence. Runs to completion once validation passed:
 * no later step can fail it. `out` was already zeroed by the caller-facing
 * entry point. */
static bool set_mode_sequence(uint32_t port, const calc::Timing &t, uint64_t fb_pa, uint32_t fb_stride,
                              uint32_t dlist_slot, bool is_hdmi, bool scdc_supported,
                              ModeSetResult &out) noexcept {
    const bool d0 = (static_cast<uint32_t>(g_hvs_id) == calc::kHvsIdD0);
    const bool hdr = (t.hdr_peak != 0u);
    const uint32_t pclk_hz = t.pclk_hz;
    const uint32_t link_hz = t.link_hz();
    const bool need_scdc = calc::needs_scdc(link_hz, scdc_supported); /* spec 3 */
    const bool hpos = calc::h_sync_positive(t);
    const bool vpos = calc::v_sync_positive(t);

    const PortRegions &pr = g_port_regions[port];
    const calc::HvsChannelOffsets hvs_off = calc::hvs_channel_offsets(d0, port);
    const uint32_t reset_bit = kResetBitPort0 + port; /* spec 4.2: bit 1 or 2 */
    const uint32_t gate_bit = kGateBitPort0 + port;   /* spec 4.2: bit 3 or 4 */

    /* ---- Phase 1: clean shutdown (step 1). Full disable sequence, using the
     * unlocked internal variant to avoid recursive locking (spec 14). ---- */
    disable_port_sequence(port);

    /* ---- Phase 2: clocks, resets and gates. ---- */
    /* Step 2: record this port's pixel clock BEFORE computing the clocks, so
     * the choice covers both ports' current modes (quirk 11). */
    g_pixel_clk[port] = link_hz;
    /* Step 3: firmware clocks (spec 6.6). Mailbox failures are ignored. The
     * display-path clock ids are the ones display_edid.hpp declares (spec 2):
     * mbox::kClkM2mc (13), mbox::kClkPixelBvb (14), mbox::kClkDisp (16). */
    uint32_t max13 = 0u;
    const bool have_max13 = mbox::get_max_clock_rate(mbox::kClkM2mc, &max13);
    const calc::FwClockChoice clocks =
        calc::firmware_clocks(g_pixel_clk[0], g_pixel_clk[1], have_max13, max13);
    mbox::set_clock_rate(mbox::kClkM2mc, clocks.hsm_hz, 0u); /* skip_turbo = 0 */
    mbox::set_clock_state(mbox::kClkM2mc, 1u);
    mbox::set_clock_rate(mbox::kClkPixelBvb, clocks.bvb_hz, 0u);
    mbox::set_clock_state(mbox::kClkPixelBvb, 1u);
    /* Clock 16 (HVS core): request the firmware maximum only when one can be
     * read and is >= 500 MHz; the state is always set on. */
    uint32_t max16 = 0u;
    if (mbox::get_max_clock_rate(mbox::kClkDisp, &max16) && calc::hvs_max_clock(max16))
        mbox::set_clock_rate(mbox::kClkDisp, max16, 0u);
    mbox::set_clock_state(mbox::kClkDisp, 1u);
    /* Step 4: run this port's 108 MHz clock (gate bit set = gated off). */
    rmw(g_shared_dvp_ctlr, kDvpCtlrClockGate, 0u, 1u << gate_bit);
    /* Step 5: pulse this port's block reset. The value read ONCE before the
     * pulse is used for both writes (quirk 9). */
    const uint32_t s = g_shared_dvp_ctlr.rd32(kDvpCtlrSoftwareReset);
    g_shared_dvp_ctlr.wr32(kDvpCtlrSoftwareReset, s | (1u << reset_bit));
    udelay(kResetPulseUs);
    g_shared_dvp_ctlr.wr32(kDvpCtlrSoftwareReset, s & ~(1u << reset_bit));
    udelay(kResetPulseUs);
    /* Step 6: shared DVP control, written as 0 during mode set. */
    g_shared_hd.wr32(kHdDvpControl, 0u);
    /* Step 7: stop the pixel clock into the HDMI core while it is reprogrammed. */
    rmw(pr.dvp, kDvpClockStop, 1u << 1, 0u);

    /* ---- Phase 3: HVS. ---- */
    /* Step 8: one-time HVS global setup (quirk 8). */
    if (!g_hvs_global_done) hvs_global_setup(g_shared_hvs, d0);
    /* Step 9: build the eight descriptor words and publish them (spec 6.9). */
    const calc::HvsPlaneDescriptor plane =
        calc::hvs_primary_descriptor(d0, port, t.width, t.height, fb_pa, fb_stride, hdr);
    for (uint32_t i = 0; i < 8u; ++i)
        out.hvs_primary[i] = plane.words[i];
    /* Step 10: write the display list: the eight descriptor words followed by
     * TWO 0x80000000 terminators (quirk 7). The slot is masked to 12 bits. */
    const uint32_t slot = dlist_slot & 0xFFFu;
    const uint32_t list_off = calc::hvs_list_word_offset(slot);
    for (uint32_t i = 0; i < 8u; ++i)
        g_shared_hvs.wr32_relaxed(list_off + 4u * i, plane.words[i]);
    g_shared_hvs.wr32_relaxed(list_off + 32u,
                              0x80000000u); /* word 8: end marker, counted in the plane length */
    g_shared_hvs.wr32_relaxed(list_off + 36u, 0x80000000u); /* word 9: terminates the list */
    /* Step 11: full-system memory barrier before the head pointer is armed. */
    full_system_barrier();
    /* Step 12: arm the channel's list head pointer (12-bit word index). */
    g_shared_hvs.wr32(hvs_off.list_head, slot);
    /* Step 13: control 0 with reset asserted and enable cleared. */
    g_shared_hvs.wr32(hvs_off.control0, 0x40000000u);
    /* Step 14: control 1 -- no interlace (bit 0 clear), background fill enabled
     * (bit 8 set). */
    rmw(g_shared_hvs, hvs_off.control1, 1u << 8, 1u);
    /* Step 15: enable value -- sets enable and releases reset. */
    g_shared_hvs.wr32(hvs_off.control0, plane.control0);

    /* ---- Phase 4: sink scrambling and PHY. ---- */
    /* Step 16: the source scrambler is enabled EVEN IF the SCDC write to the
     * sink failed (quirk 3). */
    bool scdc_write_ok = false;
    if (need_scdc) {
        scdc_write_ok = scdc_write_reliable(port, calc::kScdcEnableByte);
        rmw(pr.hdmi_core, kCoreScramblerControl, 1u, 0u);
        g_scdc_on[port] = true;
    }
    /* Step 17: PHY init produces out.vco_div and out.rm_offset. */
    phy_init(pr.tx_phy, pr.rate_mgr, link_hz, out.vco_div, out.rm_offset);

    /* ---- Phase 5: HDMI core. ---- */
    /* Step 18: scheduler -- manual format, ignore vsync predictions. */
    rmw(pr.hdmi_core, kCoreSchedulerControl, (1u << 15) | (1u << 5), 0u);
    /* Step 19: timing words, in this order (spec 6.7). */
    pr.hdmi_core.wr32_relaxed(kCoreHorza, calc::hdmi_horza(t));
    pr.hdmi_core.wr32_relaxed(kCoreHorzb, calc::hdmi_horzb(t));
    pr.hdmi_core.wr32_relaxed(kCoreVerta0, calc::hdmi_verta(t));
    pr.hdmi_core.wr32_relaxed(kCoreVerta1, calc::hdmi_verta(t)); /* the same value goes to both fields */
    pr.hdmi_core.wr32_relaxed(kCoreVertb0, calc::hdmi_vertb0(t));
    pr.hdmi_core.wr32(kCoreVertb1, calc::hdmi_vertb1(t));
    /* Step 20: deep colour -- initial pack phase 2; depth 0 (8 bpc) or 5 (10 bpc). */
    const uint32_t depth = t.ten_bits ? 5u : 0u;
    rmw(pr.hdmi_core, kCoreDeepColorConfig1, (2u << 8) | depth, (7u << 8) | 0xFu);
    /* Step 21: GCP word 1 -- clear AV-mute (bit 4) and announce colour depth. */
    rmw(pr.hdmi_core, kCoreGcpWord1, (1u << 4) | (depth << 8), 0xFFFFu);
    /* Step 22: send General Control Packets. */
    rmw(pr.hdmi_core, kCoreGcpConfig, 1u << 31, 0u);
    /* Step 23: no pixel repetition. */
    rmw(pr.hdmi_core, kCoreMiscControl, 0u, 0xFu);
    /* Step 24: the pixel clock runs again. */
    pr.dvp.wr32(kDvpClockStop, 0u);

    /* ---- Phase 6: PixelValve. ---- */
    /* Step 25: reset the PixelValve FIFO: two separate RMW writes, in order. */
    rmw(pr.pixel_valve, kPvControl, 0u, 1u);
    rmw(pr.pixel_valve, kPvControl, 1u << 1, 0u);
    /* Step 26: PV registers, in this order. */
    pr.pixel_valve.wr32(kPvHoriza, calc::pv_horiza(t));
    pr.pixel_valve.wr32(kPvHorzb, calc::pv_horzb(t));
    pr.pixel_valve.wr32(kPvVControl,
                        calc::kPvVerticalControlInitial); /* odd timing + continuous, video off */
    pr.pixel_valve.wr32(kPvEvenFieldVsyncDelay, 0u);
    pr.pixel_valve.wr32(kPvVertra, calc::pv_vertra(t));
    pr.pixel_valve.wr32(kPvVertb, calc::pv_vertb(t));
    pr.pixel_valve.wr32(kPvMuxConfig, calc::kPvMuxConfig); /* no swap */
    pr.pixel_valve.wr32(kPvPipeInitControl, calc::kPvPipeInit);
    /* Step 27: program, then enable, the PV control word (FIFO level 46). */
    pr.pixel_valve.wr32(kPvControl, calc::kPvControlProgrammed);
    pr.pixel_valve.wr32(kPvControl, calc::kPvControlEnabled);

    /* ---- Phase 7: colour path and FIFO mode. ---- */
    /* Step 28: CSC and DVP interface registers, in this order (spec 6.11). */
    pr.csc.wr32(kCscRow1Coeffs12, calc::kCscRow1Coeffs12);
    pr.csc.wr32(kCscRow1Coeffs34, calc::kCscRow1Coeffs34);
    pr.csc.wr32(kCscRow2Coeffs12, calc::kCscRow2Coeffs12);
    pr.csc.wr32(kCscRow2Coeffs34, calc::kCscRow2Coeffs34);
    pr.csc.wr32(kCscRow3Coeffs12, calc::kCscRow3Coeffs12);
    pr.csc.wr32(kCscRow3Coeffs34, calc::kCscRow3Coeffs34);
    pr.dvp.wr32(kDvpVecInterfaceConfig, calc::kDvpVideoInterfaceConfig);
    pr.dvp.wr32(kDvpVecInterfaceXbar, calc::kDvpVideoInterfaceXbar);
    pr.csc.wr32(kCscChannelControlReg, calc::kCscChannelControl);
    pr.csc.wr32(kCscControlReg, calc::kCscControl); /* enable + custom matrix, last */
    /* Step 29: HDMI output FIFO in master mode; every other bit 0. */
    pr.hdmi_core.wr32(kCoreFifoControl, 0x00000001u);

    /* ---- Phase 8: start video. ---- */
    /* Step 30: PixelValve video enable. */
    rmw(pr.pixel_valve, kPvVControl, 1u, 0u);
    /* Step 31: video control (spec 6.12). Write V, then V with bit 18 (blank
     * pixel) cleared. Bit 31 is never cleared anywhere (erratum). */
    const uint32_t v = calc::video_control_value(g_shared_hd.rd32(vid_ctl_offset(port)), hpos, vpos);
    g_shared_hd.wr32(vid_ctl_offset(port), v);
    g_shared_hd.wr32(vid_ctl_offset(port), v & ~calc::kVidBlankPixel);
    /* Step 32: HDMI or DVI mode at the scheduler. */
    if (is_hdmi) {
        rmw(pr.hdmi_core, kCoreSchedulerControl, 1u, 0u); /* select HDMI mode */
        poll_reg(pr.hdmi_core, kCoreSchedulerControl, 1u << 1, 1u << 1, kSchedulerPollMs);
        rmw(pr.hdmi_core, kCorePacketRamConfig, 1u << 16, 0u); /* packet RAM enable */
        write_hdr_infoframe(pr.hdmi_core, pr.packet_ram, t.hdr_peak);
        write_avi_infoframe(pr.hdmi_core, pr.packet_ram, t.vic, t.width, t.height, hdr); /* spec 11.4 */
    } else {
        rmw(pr.hdmi_core, kCoreSchedulerControl, 0u, 1u); /* select DVI mode */
        poll_reg(pr.hdmi_core, kCoreSchedulerControl, 1u << 1, 0u, kSchedulerPollMs);
        /* DVI sink: no InfoFrame; the packet RAM keeps only the RAM-enable bit
         * (quirk 12). */
    }
    /* Step 33: recenter the HDMI output FIFO. */
    fifo_recenter(pr.hdmi_core);
    /* Step 34: re-assert scrambling once TMDS is live. Some active HDMI-to-
     * DisplayPort adapters reset their SCDC state while the TMDS clock is
     * absent, or finish booting after the DDC EEPROM already answers. */
    if (need_scdc) {
        kpi_IOSleep(kScdcLiveMs);
        if (scdc_write_reliable(port, calc::kScdcEnableByte)) scdc_write_ok = true;
    }

    /* ---- Phase 9: results. ---- */
    /* Step 35: fill out. vco_div, rm_offset and hvs_primary were set earlier. */
    out.ok = true;
    out.hvs_d0 = d0;
    out.pclk_hz = pclk_hz;
    out.hvs_ctrl0 = g_shared_hvs.rd32(hvs_off.control0); /* a fresh read of channel control 0 */
    out.link_hz = link_hz;
    out.deep_color = pr.hdmi_core.rd32(kCoreDeepColorConfig1);
    out.gcp_config = pr.hdmi_core.rd32(kCoreGcpConfig);
    out.gcp_word = pr.hdmi_core.rd32(kCoreGcpWord1);
    /* Step 36: one log line tagged [malum:kms]; wording is free. */
    klog("[malum:kms] port %u: %ux%u refresh %u pclk %u kHz %s D=%u RM=0x%08x "
         "scdc %s/%s ctrl0=0x%08x hdr=%u\n",
         port, static_cast<uint32_t>(t.width), static_cast<uint32_t>(t.height), t.refresh_mhz,
         pclk_hz / 1000u, d0 ? "D0" : "C0", out.vco_div, out.rm_offset, need_scdc ? "needed" : "off",
         scdc_write_ok ? "ok" : "fail", out.hvs_ctrl0, static_cast<unsigned>(t.hdr_peak));
    klog("[malum:kms] port %u: asked for %u bits per color, link %u kHz, deep color 0x%08x, control packet "
         "0x%08x 0x%08x\n",
         port, t.ten_bits ? 10u : 8u, link_hz / 1000u, out.deep_color, out.gcp_config, out.gcp_word);
    /* Step 37 */
    return true;
}

bool set_mode(uint32_t port, const mbox::EdidTiming &timing, uint64_t fb_pa, uint32_t fb_stride,
              uint32_t dlist_slot, bool is_hdmi, bool scdc_supported, ModeSetResult &out,
              void (*accepted)(void *) noexcept, void *arg) noexcept {
    /* Step 1 of spec 10.1: zero every byte of out. Every failure path returns
     * false with out all zero and no hardware written. */
    mem_zero(&out, sizeof(out));
    ensure_lock();
    lock_engine();
    bool ok = false;
    if (supported_locked() && port < 2u && ensure_port_mapped(port)) {
        const calc::Timing t = to_calc_timing(timing);
        /* Step 3: timing/argument checks (spec 6.1). Nothing has been written to
         * hardware up to this point. */
        if (calc::timing_accepts(t, fb_pa, fb_stride)) {
            if (accepted) accepted(arg);
            ok = set_mode_sequence(port, t, fb_pa, fb_stride, dlist_slot, is_hdmi, scdc_supported, out);
        }
    }
    unlock_engine();
    return ok;
}

} // namespace malum::hdmi_kms