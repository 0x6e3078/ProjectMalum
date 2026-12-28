// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
#pragma once
/* Internal contract between src/hdmi_audio_hw.cpp (hardware side: clock gate, MAI, ACR,
 * InfoFrame packet RAM, DMA channel, sample ring, sink/link state machine, the five public
 * interface functions) and src/hdmi_audio_engine.cpp (the IOAudioFamily device/engine), plus
 * every register offset and bit value grouped by hardware block. */

#include <stddef.h>
#include <stdint.h>

#include "hdmi_audio_calc.hpp"
#include "vma2_kpi.hpp"

namespace malum::hdmi_audio {

/* ------------------------------------------------------------------ */
/* Section 4.1: physical base addresses of the BCM2712 register banks.  */
/* ------------------------------------------------------------------ */
inline constexpr uint64_t kDvpClockBase = 0x107C700000ULL;           /* spec 4.1: DVP clock & reset */
inline constexpr uint64_t kHdMaiBase = calc::kHdMaiBlockBase;        /* spec 4.1: HD / MAI shared block */
inline constexpr uint64_t kHdMaiWindowHdmi0 = calc::kMaiWindowHdmi0; /* spec 4.1: MAI window +0x10 */
inline constexpr uint64_t kHdMaiWindowHdmi1 = calc::kMaiWindowHdmi1; /* spec 4.1: MAI window +0x30 */
inline constexpr uint64_t kHdmiCoreBase0 = 0x107C701400ULL;          /* spec 4.1: HDMI0 core */
inline constexpr uint64_t kHdmiCoreBase1 = 0x107C706400ULL;          /* spec 4.1: HDMI1 core */
inline constexpr uint64_t kHdmiPhyBase0 = 0x107C701D00ULL;           /* spec 4.1: HDMI0 TX PHY */
inline constexpr uint64_t kHdmiPhyBase1 = 0x107C706D00ULL;           /* spec 4.1: HDMI1 TX PHY */
inline constexpr uint64_t kHdmiRmBase0 = 0x107C702000ULL;            /* spec 4.1: HDMI0 rate manager */
inline constexpr uint64_t kHdmiRmBase1 = 0x107C707000ULL;            /* spec 4.1: HDMI1 rate manager */
inline constexpr uint64_t kPacketRamBase0 = 0x107C703800ULL;         /* spec 4.1: HDMI0 packet RAM */
inline constexpr uint64_t kPacketRamBase1 = 0x107C708800ULL;         /* spec 4.1: HDMI1 packet RAM */
inline constexpr uint64_t kDma40Base = 0x1000010600ULL;              /* spec 4.1: DMA40 controller */
inline constexpr uint32_t kDmaChannel10Offset = 0x400u; /* spec 4.1/9.1: ch 10 = base + 4*0x100 */

/* ------------------------------------------------------------------ */
/* Section 5.1: DVP clock gate block.                                   */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kDvpMiscConfigOffset = 0x08u; /* spec 5.1: DVP_HT_RPI_MISC_CONFIG */
inline constexpr uint32_t kDvpGateHdmi0Bit = 3u; /* spec 5.1: HDMI0 108 MHz audio clock gate (active low) */
inline constexpr uint32_t kDvpGateHdmi1Bit = 4u; /* spec 5.1: HDMI1 108 MHz audio clock gate (active low) */

/* ------------------------------------------------------------------ */
/* Section 5.2: HD / MAI block registers (offsets from the MAI base).   */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kMaiCtl = 0x00u;            /* spec 5.2: HDMI_MAI_CTL */
inline constexpr uint32_t kMaiCtlReset = 1u << 0;     /* spec 5.2: RESET */
inline constexpr uint32_t kMaiCtlErrorf = 1u << 1;    /* spec 5.2: ERRORF (W1C) */
inline constexpr uint32_t kMaiCtlErrore = 1u << 2;    /* spec 5.2: ERRORE (W1C) */
inline constexpr uint32_t kMaiCtlEnable = 1u << 3;    /* spec 5.2: ENABLE */
inline constexpr uint32_t kMaiCtlChnumShift = 4u;     /* spec 5.2: CHNUM [7:4] */
inline constexpr uint32_t kMaiCtlParen = 1u << 8;     /* spec 5.2: PAREN (unused) */
inline constexpr uint32_t kMaiCtlFlush = 1u << 9;     /* spec 5.2: FLUSH (W) */
inline constexpr uint32_t kMaiCtlEmpty = 1u << 10;    /* spec 5.2: EMPTY (RO) */
inline constexpr uint32_t kMaiCtlFull = 1u << 11;     /* spec 5.2: FULL (RO) */
inline constexpr uint32_t kMaiCtlWholeSmp = 1u << 12; /* spec 5.2: WHOLSMP */
inline constexpr uint32_t kMaiCtlChalign = 1u << 13;  /* spec 5.2: CHALIGN */
inline constexpr uint32_t kMaiCtlBusy = 1u << 14;     /* spec 5.2: BUSY (RO) */
inline constexpr uint32_t kMaiCtlDlate = 1u << 15;    /* spec 5.2: DLATE (W1C) */
/* Running stream: whole samples, channel-aligned, enabled; the channel count goes with it. */
inline constexpr uint32_t kMaiCtlRun = kMaiCtlWholeSmp | kMaiCtlChalign | kMaiCtlEnable;
/* The bits software sets, without the status and write-one-to-clear ones. */
inline constexpr uint32_t kMaiCtlSetup = kMaiCtlReset | kMaiCtlEnable | (0xFu << kMaiCtlChnumShift) |
                                         kMaiCtlParen | kMaiCtlWholeSmp | kMaiCtlChalign;
inline constexpr uint32_t kMaiThr = 0x04u;               /* spec 5.2/7.1: HDMI_MAI_THR */
inline constexpr uint32_t kMaiFmt = 0x08u;               /* spec 5.2: HDMI_MAI_FMT */
inline constexpr uint32_t kMaiFmtSampleRateShift = 8u;   /* spec 5.2: SAMPLE_RATE [15:8] */
inline constexpr uint32_t kMaiFmtAudioFormatShift = 16u; /* spec 5.2: AUDIO_FORMAT [23:16]; 2 = LPCM */
inline constexpr uint32_t kMaiFmtLpcm = 2u;              /* spec 6.2 item 5: AUDIO_FORMAT = 2 (LPCM) */
inline constexpr uint32_t kMaiData = 0x0Cu;              /* spec 5.2: HDMI_MAI_DATA (W) */
inline constexpr uint32_t kMaiSmp = 0x10u;               /* spec 5.2/6.3: HDMI_MAI_SMP */

/* ------------------------------------------------------------------ */
/* Section 5.3: HDMI core block registers.                              */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kHdmiMaiChannelMap = 0x0A4u;            /* spec 5.3: HDMI_MAI_CHANNEL_MAP */
inline constexpr uint32_t kHdmiMaiConfig = 0x0A8u;                /* spec 5.3: HDMI_MAI_CONFIG */
inline constexpr uint32_t kHdmiMaiConfigChannelMaskShift = 0u;    /* spec 5.3: CHANNEL_MASK [15:0] */
inline constexpr uint32_t kHdmiMaiConfigBitReverse = 1u << 26;    /* spec 5.3: BIT_REVERSE */
inline constexpr uint32_t kHdmiMaiConfigFormatReverse = 1u << 27; /* spec 5.3: FORMAT_REVERSE */
inline constexpr uint32_t kHdmiAudioPacketConfig = 0x0C0u;        /* spec 5.3: HDMI_AUDIO_PACKET_CONFIG */
inline constexpr uint32_t kHdmiCeAMaskShift = 0u;                 /* spec 5.3: CEA_MASK [7:0] */
inline constexpr uint32_t kHdmiForceAudioLayout = 1u << 8;        /* spec 5.3: FORCE_AUDIO_LAYOUT */
inline constexpr uint32_t kHdmiAudioLayout = 1u << 9;             /* spec 5.3: AUDIO_LAYOUT */
inline constexpr uint32_t kHdmiBFrameIdentifierShift = 10u;       /* spec 5.3: B_FRAME_IDENTIFIER [13:10] */
inline constexpr uint32_t kHdmiForceBFrame = 1u << 18;            /* spec 5.3: FORCE_B_FRAME */
inline constexpr uint32_t kHdmiForceSamplePresent = 1u << 19;     /* spec 5.3: FORCE_SAMPLE_PRESENT */
inline constexpr uint32_t kHdmiZeroInactive = 1u << 24;       /* spec 5.3: ZERO_DATA_ON_INACTIVE_CHANNELS */
inline constexpr uint32_t kHdmiZeroFlat = 1u << 29;           /* spec 5.3: ZERO_DATA_ON_SAMPLE_FLAT */
inline constexpr uint32_t kHdmiRamPacketConfig = 0x0C4u;      /* spec 5.3: HDMI_RAM_PACKET_CONFIG */
inline constexpr uint32_t kHdmiRamPacketEnableBit = 16u;      /* spec 5.3/8.3: RAM_PACKET_ENABLE */
inline constexpr uint32_t kHdmiRamPacketStatus = 0x0CCu;      /* spec 5.3: HDMI_RAM_PACKET_STATUS (RO) */
inline constexpr uint32_t kHdmiCrpCfg = 0x0D0u;               /* spec 5.3: HDMI_CRP_CFG */
inline constexpr uint32_t kHdmiCrpExternalCts = 1u << 24;     /* spec 5.3: EXTERNAL_CTS_EN */
inline constexpr uint32_t kHdmiCrpDisable = 1u << 25;         /* spec 5.3/6.5: DISABLE */
inline constexpr uint32_t kHdmiCts0 = 0x0D4u;                 /* spec 5.3: HDMI_CTS_0 */
inline constexpr uint32_t kHdmiCts1 = 0x0D8u;                 /* spec 5.3: HDMI_CTS_1 */
inline constexpr uint32_t kHdmiSchedulerControl = 0x0E8u;     /* spec 5.3: HDMI_SCHEDULER_CONTROL */
inline constexpr uint32_t kHdmiSchedulerModeHdmi = 1u << 0;   /* spec 5.3: MODE_HDMI */
inline constexpr uint32_t kHdmiSchedulerHdmiActive = 1u << 1; /* spec 5.3/12.2: HDMI_ACTIVE */
inline constexpr uint32_t kHdmiHotplug = 0x1C8u;              /* spec 5.3: HDMI_HOTPLUG (diagnostic only) */
inline constexpr uint32_t kHdmiHotplugConnected = 1u << 0;    /* spec 12.2: CONNECTED */

/* ------------------------------------------------------------------ */
/* Section 5.4: HDMI packet RAM.                                        */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kPacketSlotStride = 0x24u;        /* spec 5.4: 9 x 32-bit words per slot */
inline constexpr uint32_t kAudioInfoFrameType = 0x84u;      /* spec 8.1: Audio InfoFrame type byte */
inline constexpr uint32_t kAudioInfoFrameSlot = 4u;         /* spec 8.2: slot = type - 0x80 */
inline constexpr uint32_t kAudioInfoFrameSlotBit = 1u << 4; /* spec 8.2: enable-bit mask 0x10 */
inline constexpr uint32_t kPacketSlotWords = 9u;            /* spec 5.4: 9 words per slot */

/* ------------------------------------------------------------------ */
/* Section 5.5: HDMI TX PHY readback registers (audio is read-only).    */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kPhyPllRefclk = 0x01Cu;       /* spec 5.5: PLL_REFCLK */
inline constexpr uint32_t kPhyRefclkSelCmos = 1u << 13; /* spec 5.5/11.2: REFCLK_SEL_CMOS */
inline constexpr uint32_t kPhyPostKdiv = 0x028u;        /* spec 5.5: PLL_POST_KDIV */
inline constexpr uint32_t kPhyPostBypassEn = 1u << 4;   /* spec 5.5/11.2: BYPASS_EN */
inline constexpr uint32_t kPhyVcoClkDiv = 0x02Cu;       /* spec 5.5: PLL_VCOCLK_DIV */
inline constexpr uint32_t kPhyVcodivEn = 1u << 10;      /* spec 5.5/11.2: VCODIV_EN */
inline constexpr uint32_t kPhyPllCfg = 0x044u;          /* spec 5.5: PLL_CFG (diagnostic) */
inline constexpr uint32_t kPhyTmdsWordSel = 0x054u;     /* spec 5.5: TMDS_CLK_WORD_SEL (diagnostic) */

/* ------------------------------------------------------------------ */
/* Section 5.6: rate manager readback registers.                        */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kRmControl = 0x000u;      /* spec 5.6: HDMI_RM_CONTROL (diagnostic) */
inline constexpr uint32_t kRmOffset = 0x018u;       /* spec 5.6: HDMI_RM_OFFSET */
inline constexpr uint32_t kRmOffsetOnly = 1u << 31; /* spec 5.6/11.2: OFFSET_ONLY */
inline constexpr uint32_t kRmFormat = 0x01Cu;       /* spec 5.6: HDMI_RM_FORMAT (diagnostic) */

/* ------------------------------------------------------------------ */
/* Section 5.7: DMA40 channel registers (offsets from the channel base).*/
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kDmaCs = 0x000u;                /* spec 5.7: CS */
inline constexpr uint32_t kDmaCsActive = 1u << 0;         /* spec 5.7: ACTIVE */
inline constexpr uint32_t kDmaCsEnd = 1u << 1;            /* spec 5.7: END (W1C) */
inline constexpr uint32_t kDmaCsInt = 1u << 2;            /* spec 5.7: INT (W1C) */
inline constexpr uint32_t kDmaCsDreq = 1u << 3;           /* spec 5.7: DREQ (RO) */
inline constexpr uint32_t kDmaCsProtShift = 8u;           /* spec 5.7: PROT [9:8], must be 3 */
inline constexpr uint32_t kDmaCsProt = 3u << 8;           /* spec 5.7: non-secure/unprivileged normal */
inline constexpr uint32_t kDmaCsErr = 1u << 10;           /* spec 5.7: ERR */
inline constexpr uint32_t kDmaCsQosShift = 16u;           /* spec 5.7/9.5: QOS [19:16] */
inline constexpr uint32_t kDmaCsPanicQosShift = 20u;      /* spec 5.7/9.5: PANIC_QOS [23:20] */
inline constexpr uint32_t kDmaCsTransactions = 1u << 25;  /* spec 5.7: TRANSACTIONS (RO) */
inline constexpr uint32_t kDmaCsWaitForWrites = 1u << 28; /* spec 5.7/9.5: WAIT_FOR_WRITES */
inline constexpr uint32_t kDmaCsDisdebug = 1u << 29;      /* spec 5.7/9.5: DISDEBUG */
inline constexpr uint32_t kDmaCsAbort = 1u << 30;         /* spec 5.7: ABORT (W) */
inline constexpr uint32_t kDmaCsHalt = 1u << 31;          /* spec 5.7: HALT (W) */
inline constexpr uint32_t kDmaCb = 0x004u;                /* spec 5.7: CB, physical address >> 5 */
inline constexpr uint32_t kDmaDebug = 0x00Cu;             /* spec 5.7: DEBUG */
inline constexpr uint32_t kDmaDebugReset = 1u << 23;      /* spec 5.7: RESET */
inline constexpr uint32_t kDmaDebugErrorShift = 0u;       /* spec 5.7: [3:0] error flags */
inline constexpr uint32_t kDmaTi = 0x010u;                /* spec 5.7: TI (RO active) */
inline constexpr uint32_t kDmaSrc = 0x014u;               /* spec 5.7: SRC (RO active) */
inline constexpr uint32_t kDmaSrci = 0x018u;              /* spec 5.7: SRCI (RO active) */
inline constexpr uint32_t kDmaDest = 0x01Cu;              /* spec 5.7: DEST (RO active) */
inline constexpr uint32_t kDmaDesti = 0x020u;             /* spec 5.7: DESTI (RO active) */
inline constexpr uint32_t kDmaLen = 0x024u;               /* spec 5.7: LEN (RO active) */
inline constexpr uint32_t kDmaNextCb = 0x028u;            /* spec 5.7: NEXT_CB (RO active) */

/* ------------------------------------------------------------------ */
/* Section 10.1: sample ring geometry.                                  */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kIecBlockSize = 192u; /* spec 10.2: IEC 60958 block = 192 frames */
inline constexpr uint32_t kRingBlocks = 64u;    /* spec 10.1: 64 IEC blocks */
inline constexpr uint32_t kRingFrames = kRingBlocks * kIecBlockSize; /* spec 10.1: 12,288 frames */
/* spec 10.1: one 4-byte word per channel, 98,304 bytes for stereo */
inline constexpr uint32_t ring_bytes_for(uint32_t channels) noexcept {
    return kRingFrames * channels * 4u;
}
inline constexpr uint32_t kCbSize = 32u;     /* spec 5.8: 32-byte control block */
inline constexpr uint32_t kDmaChannel = 10u; /* spec 9.1: DMA40 channel 10 */

/* ------------------------------------------------------------------ */
/* Section 12.3: atomic sink state word layout.                         */
/* ------------------------------------------------------------------ */
inline constexpr uint32_t kSinkReady = 1u << 0;       /* spec 12.3: READY */
inline constexpr uint32_t kSinkInvalidated = 1u << 1; /* spec 12.3: INVALIDATED */
inline constexpr uint32_t kSinkGenerationShift = 2u;  /* spec 12.3: generation [31:2] */

/* ------------------------------------------------------------------ */
/* Section 3.2: capture limits.                                         */
/* ------------------------------------------------------------------ */
inline constexpr size_t kMonitorNameMax = 32u; /* spec 3.2: 31 characters plus NUL */

inline uint64_t mach_ms(uint32_t ms) noexcept {
    uint64_t t = 0;
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(ms) * 1000000ULL, &t);
    return t;
}

/* Watchdog timing (spec 13.4, implementer's choice; see NOTES.md): poll period 10 ms is well
 * under half the 64 ms ring period at 192 kHz; stall threshold 50 ms is 5 poll periods and
 * still below one ring period at the highest supported rate. */
inline constexpr uint32_t kWatchdogPollMs = 10u;
inline constexpr uint32_t kWatchdogStallMs = 50u;

/* Round 9 policies: settle time after a sink (re)appears before the transport joins it, how long a
 * transport has to run before earlier failures are forgotten, the counter publishing period, and the
 * length of the volume/mute ramp in frames (5 ms at 48 kHz). */
inline constexpr uint32_t kSinkSettleMs = 500u;
inline constexpr uint32_t kTransportStableMs = 60000u;
inline constexpr uint32_t kPublishPeriodMs = 1000u;
inline constexpr uint32_t kGainRampFrames = 256u;

/* Position-source fault constants (spec 13.4;
 * implementer's choices documented in NOTES.md "Round-8 fixes"):
 * - kConsecutiveRejectFault: consecutive rejected readings that trigger a position-source
 *   fault (spec 13.4 trigger 1). 5 ≈ 50 ms at the 10 ms poll period — a transient
 *   CB-reload race or bus-read glitch produces at most 1-2 rejected ticks.
 * - kProbeSpinNs / kProbeRateFactor: the deliberate-delay non-aliasing raw-rate probe
 *   (spec 10.4 / 13.4 trigger 2) separates its two raw-address readings with a
 *   kpi_mach_absolute_time() spin of kProbeSpinNs = 750 µs (the Mach equivalent of
 *   750,000 ns via kpi_nanoseconds_to_absolutetime), so a correctly paced stream
 *   advances by several bursts inside the window instead of one. It classifies a
 *   position-source fault only when the wrapped advance strictly exceeds the
 *   burst-derived floor 2 x B_burst (hw_probe_floor_bytes: 128 bytes with
 *   BURST_LENGTH = 3 + SIZE_128) AND the implied rate R_raw > 4 x fs. */
inline constexpr uint32_t kConsecutiveRejectFault = 5u;
inline constexpr uint64_t kProbeSpinNs = 750000ULL; /* T_probe = 750 µs (spec 10.4) */
inline constexpr uint32_t kProbeRateFactor = 4u;

/* IOAudioEngine startEngine returns kIOReturnOffline = 0xe00002d7 on hardware start failure
 * (spec 13.4 step 4: note vma2_kpi.hpp's kIOReturnOffline alias is 0xe00002d9 = NotAttached). */
inline constexpr int32_t kOfflineReturn = static_cast<int32_t>(0xe00002d7U);

/* kIOReturnNoResources = 0xe00002be per IOKit/IOReturn.h (spec 13.4 step 2: null engine work
 * loop). vma2_kpi.hpp does not define this return code, so name it here. */
inline constexpr int32_t kNoResourcesReturn = static_cast<int32_t>(0xe00002beU);

/* IOAudioEngine sample offset at up to 48 kHz (spec 13.1, implementer's choice): 512 frames cover the MAI FIFO
 * depth (<= 32 frames), the DMA40 burst prefetch (2 frames) and 10 ms of scheduling delay. Higher rates get
 * the same time (calc::offset_for_rate). */
inline constexpr uint32_t kSampleOffsetFrames = 512u;

/* Per-stream individual log caps (spec 14 item 13, implementer's choices):
 * - the first kBackwardStepLogCap rejected backward steps are logged individually with
 *   the raw 40-bit DMA source address A, k and L, then only counted;
 *   the same cap applies to individual late-tick logs (kLateTickLogCap);
 * - the first kControlLogCap accepted volume/mute value changes per control are logged. */
inline constexpr uint32_t kBackwardStepLogCap = 8u;
inline constexpr uint32_t kLateTickLogCap = 8u;
inline constexpr uint32_t kControlLogCap = 8u;

/* ------------------------------------------------------------------ */
/* Hardware-side API implemented by src/hdmi_audio_hw.cpp.              */
/* ------------------------------------------------------------------ */

/* FDT/DMA/queue preparation performed by register_device() before the IOAudioFamily objects
 * are built. Returns true when the hardware is claimed and the DMA ring is live. */
bool hw_prepare() noexcept;

/* Frame the ring position will be at right now; called immediately before the DMA is kicked. */
using resume_frame_fn = uint32_t (*)(void *ctx);

/* The most channels there is room for. */
uint32_t hw_max_channels() noexcept;

/* Lay the ring out for a format. Only while nothing plays; the caller fills the ring afterwards. */
void hw_set_format(const calc::pcm_format &f) noexcept;
uint32_t hw_ring_bytes() noexcept;

/* Can the video mode on the connector that plays carry this (calc::format_fits)? True while there is none. */
bool hw_format_fits(uint32_t channels, uint32_t rate_hz) noexcept;

/* The malum_hdmi_audio_unproven boot argument (calc::kUnproven*). */
uint32_t hw_unproven() noexcept;

/* Start the audio hardware path at `rate_hz` (spec 6.2 + 8.4 + 9.3 + 10.3) on the port pick_port()
 * chooses. The DMA starts at frame 0, or at the frame `resume` returns when it is not null. The caller has
 * filled the ring. Returns kIOReturnSuccess on success; on failure everything it touched is undone. */
int32_t hw_start_stream(uint32_t rate_hz, resume_frame_fn resume, void *ctx) noexcept;

/* Stop the audio hardware path (spec 6.5 + 9.4 + 8.4 restore). Returns kIOReturnSuccess when
 * the DMA channel reached idle, kIOReturnIOError when it is stuck (ring stays pinned). */
int32_t hw_stop_stream() noexcept;

/* True once the DMA channel got stuck or the machine is going down: no start can succeed any more. */
bool hw_unusable() noexcept;

/* True while the running stream's link is still the one it was started on (state word unchanged and, only
 * then, unchanged clock registers). */
bool hw_stream_link_ok() noexcept;

/* Both ports' sink state words in one value; changes whenever a sink comes, goes or is replaced. */
uint64_t hw_sink_key() noexcept;

/* MAI sticky error flags (ERRORF | ERRORE | DLATE) seen since the last call; clears them. */
uint32_t hw_take_mai_errors() noexcept;

/* What the running (or last) stream was programmed with, and how the hardware has behaved since boot, for
 * the published counters. */
struct hw_stream_info {
    uint32_t port;
    uint32_t acr_n;
    uint32_t acr_cts;
    uint64_t tmds_hz;
    uint64_t kick_time;     /* Mach time at which the DMA was let go */
    uint32_t start_us;      /* duration of the last start attempt, good or bad */
    uint32_t start_max_us;  /* the longest one */
    uint32_t mai_recovered; /* MAIs left running by a lost link and reset by the next start */
    uint32_t ctl_changed;   /* times clearing the FIFO flags disturbed the MAI setup */
    uint32_t infoframe_bad; /* packet words that read back differently, over all starts */
};
hw_stream_info hw_get_stream_info() noexcept;

/* What the port's registers hold while a stream runs: shows that a format is set up on the wire side without
 * anything having to receive it. False, with zeros, when nothing of ours runs there. */
struct hw_wire_state {
    uint32_t mai_ctl, mai_fmt, mai_smp, mai_thr;
    uint32_t mai_config, channel_map, packet_config, crp_cfg, cts, ram_config, ram_status;
};
bool hw_read_wire_state(hw_wire_state &out) noexcept;

/* Read the live DMA40 playback frame index (spec 10.4). True and sets `frame` when the
 * channel is active and the source pointer is inside the ring; also sets `source_addr`
 * to the raw 40-bit DMA source address A = SRC | ((SRCI & 0xFF) << 32) (spec 10.4 step 2,
 * retained for the backward-step diagnostic logs) and `len_rem` to the live remaining
 * byte count L_rem = LEN & 0x3FFFFFFF (spec 10.4 step 2; the watchdog uses (A, L_rem)
 * to separate a frozen DMA from a moving-but-aliased position source). */
bool hw_dma_frame_index(uint32_t &frame, uint64_t &source_addr, uint32_t &len_rem) noexcept;

/* Physical base of the sample ring (spec 10.1); 0 before hw_prepare() succeeds. The
 * watchdog's first-readable-tick raw-motion rule compares A against this address. */
uint64_t hw_ring_phys() noexcept;

/* Burst-derived byte floor for the deliberate-delay raw-rate probe (spec 10.4):
 * 2 x B_burst with B_burst = (1 + BURST_LENGTH) x B_beat decoded from the live DMA40
 * control block (BURST_LENGTH = SRCI[11:8], B_beat = 16 bytes when SRCI[14:13] = 2 /
 * SIZE_128, else 4 bytes). 128 bytes in the Pi DT configuration (BURST_LENGTH = 3 +
 * SIZE_128); the probe faults only when the wrapped advance strictly exceeds it. */
uint32_t hw_probe_floor_bytes() noexcept;

/* Spec 14.9: log the DMA40 register dump, plus the MAI/packet registers when HDMI is active
 * and the link is still ready. */
void hw_dump_transport(const char *reason, uint32_t last_frame) noexcept;

/* The IEC 60958 subframe ring as one 64-bit word per pair of channels (the first in the low half), or nullptr.
 * Device memory: volatile, and one store per pair so the DMA never reads half of one. */
volatile uint64_t *hw_ring_base() noexcept;

/* True when a port has a live sink that takes audio (spec 12.2 condition 1). */
bool hw_link_ready() noexcept;

/* Sink product name captured at boot ("HDMI" fallback); valid once a sink is ready. */
const char *hw_sink_name() noexcept;

/* The LPCM descriptors of the sink that would play now, else of the one the device was published for. */
const calc::lpcm_caps &hw_sink_caps() noexcept;

/* Raw malum_hdmi_audio_thr boot-arg override for HDMI_MAI_THR (spec 7.3); 0 = use default. */
uint32_t hw_thr_override() noexcept;

/* Build the default HDMI_MAI_THR word for a stepping (spec 7.2): C0 uses 6-bit fields at
 * shifts 0/8/16/24, D0 uses 7-bit fields at shifts 0/7/15/23 (spec 7.1). */
uint32_t hw_thr_default_word(bool d0) noexcept;

/* Write `frame` IEC 60958 silence frames into the DMA ring at [first, first+count) for the
 * given channel-status fs code (spec 10.3 / 13.3 erase path). */
void hw_ring_write_silence(uint32_t first, uint32_t count, uint8_t fs_code) noexcept;

/* Engine-side entry point implemented by src/hdmi_audio_engine.cpp: builds the IOAudioFamily
 * metaclasses/vtables, constructs, attaches, starts and publishes the IOAudioDevice. */
bool engine_register_device(const char *compatible) noexcept;

} // namespace malum::hdmi_audio