// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
#pragma once
/* Pure computations for the BCM2712 HDMI KMS engine (spec section 6).
 *
 * Header-only, integer-only, no hardware access and no dependency on vma2_kpi.hpp,
 * so a host unit test can include it with nothing but <cstdio>/<cstdint>.
 * Every function here mirrors one numbered rule of spec section 6; the citations
 * in the comments are the spec sections they implement. */

#include <stdint.h>

namespace malum::hdmi_kms::calc {

/* ------------------------------------------------------------------ */
/* Timing model (spec 3) and acceptance rules (spec 6.1).             */
/* ------------------------------------------------------------------ */

/* The subset of mbox::EdidTiming the engine consumes. Field names and types
 * mirror spec section 3; `preferred` is not needed by any computation. */
struct Timing {
    uint16_t width;
    uint16_t height;
    uint16_t h_blank; /* total horizontal blanking, pixels */
    uint16_t h_fp;    /* horizontal front porch, pixels */
    uint16_t h_sw;    /* horizontal sync width, pixels */
    uint16_t v_blank;
    uint16_t v_fp;
    uint16_t v_sw;
    uint32_t pclk_hz;
    uint32_t refresh_mhz;  /* logging only (spec 3) */
    uint8_t flags;         /* sync polarity bits, spec 3 */
    uint8_t vic;           /* CTA-861 VIC or 0 */
    uint8_t hdr_peak = 0u; /* EDID peak luminance code for HDR10, 0 for SDR */
    bool ten_bits = false; /* 10 bits per color on the cable instead of 8: 5/4 of the characters */
    constexpr uint32_t link_hz() const noexcept {
        return ten_bits ? static_cast<uint32_t>(static_cast<uint64_t>(pclk_hz) * 5u / 4u) : pclk_hz;
    }
};

/* Sync polarity flags in Timing::flags (spec 3, from display_edid.hpp). */
inline constexpr uint8_t kFlagHPos = 1u << 2;
inline constexpr uint8_t kFlagVPos = 1u << 3;

/* TMDS character rate equals the pixel clock: always 8 bpc RGB 4:4:4, no pixel
 * repetition (spec 3). */
inline constexpr uint32_t tmds_char_rate(uint32_t pclk_hz) noexcept {
    return pclk_hz;
}

/* pclk_hz > 340 MHz AND the caller's scdc_supported (spec 3). */
inline constexpr bool needs_scdc(uint32_t pclk_hz, bool scdc_supported) noexcept {
    return pclk_hz > 340000000u && scdc_supported;
}

/* Derived values (spec 3). Inputs are 16-bit, so the sums cannot wrap at 32 bits. */
inline constexpr uint32_t horiz_back_porch(const Timing &t) noexcept {
    return static_cast<uint32_t>(t.h_blank) - t.h_fp - t.h_sw;
}
inline constexpr uint32_t vert_back_porch(const Timing &t) noexcept {
    return static_cast<uint32_t>(t.v_blank) - t.v_fp - t.v_sw;
}
inline constexpr uint32_t h_total_pixels(const Timing &t) noexcept {
    return static_cast<uint32_t>(t.width) + t.h_blank;
}
inline constexpr uint32_t v_total_lines(const Timing &t) noexcept {
    return static_cast<uint32_t>(t.height) + t.v_blank;
}
inline constexpr bool h_sync_positive(const Timing &t) noexcept {
    return (t.flags & kFlagHPos) != 0;
}
inline constexpr bool v_sync_positive(const Timing &t) noexcept {
    return (t.flags & kFlagVPos) != 0;
}

/* Spec 6.1: set_mode accepts a timing only if ALL of T1..T8 hold. Front porches
 * may be 0, odd values are allowed, refresh_mhz and vic are not validated. */
inline constexpr bool timing_accepts(const Timing &t, uint64_t fb_pa, uint32_t fb_stride) noexcept {
    const uint32_t width = t.width;
    const uint32_t height = t.height;
    /* T1 */
    if (width < 640u || width > 4096u) return false;
    /* T2 */
    if (height < 480u || height > 2160u) return false;
    /* T3 */
    if (t.pclk_hz < 25000000u || t.link_hz() > 600000000u) return false;
    /* T4/T5: the sums h_fp+h_sw and v_fp+v_sw must not wrap; inputs are 16-bit. */
    const uint32_t fp_sw_h = static_cast<uint32_t>(t.h_fp) + t.h_sw;
    const uint32_t fp_sw_v = static_cast<uint32_t>(t.v_fp) + t.v_sw;
    if (static_cast<uint32_t>(t.h_blank) <= fp_sw_h) return false;
    if (static_cast<uint32_t>(t.v_blank) <= fp_sw_v) return false;
    /* T6 */
    if (t.h_sw == 0 || t.v_sw == 0) return false;
    /* T7 */
    if (fb_pa == 0) return false;
    /* T8 */
    if (fb_stride < width * 4u) return false; /* width*4 <= 16384, no wrap */
    return true;
}

/* ------------------------------------------------------------------ */
/* VCO divider and VCO frequency (spec 6.2).                          */
/* ------------------------------------------------------------------ */

inline constexpr uint64_t kVcoMinHz = 8000000000ULL;  /* legal VCO window low edge  */
inline constexpr uint64_t kVcoMaxHz = 12000000000ULL; /* legal VCO window high edge */

struct VcoPlan {
    uint64_t d_min;
    uint64_t d_max;
    uint64_t d;
    uint64_t vco_hz;
};

/* D_min: smallest D >= 1 with TMDS*D*10 >= 8 GHz (ceil division).
 * D_max: from D_min, keep incrementing while TMDS*(D+1)*10 < 12 GHz (strict <,
 * so a VCO of exactly 12 GHz is never reached by incrementing).
 * D: midpoint of the legal range, rounded down -- NOT the smallest divider. */
inline constexpr VcoPlan vco_plan(uint32_t tmds_hz) noexcept {
    const uint64_t x = static_cast<uint64_t>(tmds_hz) * 10ULL;
    uint64_t d_min = (kVcoMinHz + x - 1ULL) / x; /* ceil(8 GHz / x) */
    if (d_min < 1ULL) d_min = 1ULL;
    uint64_t d_max = d_min;
    while (static_cast<uint64_t>(tmds_hz) * (d_max + 1ULL) * 10ULL < kVcoMaxHz)
        ++d_max;
    const uint64_t d = d_min + (d_max - d_min) / 2ULL;
    VcoPlan p;
    p.d_min = d_min;
    p.d_max = d_max;
    p.d = d;
    p.vco_hz = static_cast<uint64_t>(tmds_hz) * 10ULL * d;
    return p;
}

/* ------------------------------------------------------------------ */
/* Rate-manager offset (spec 6.3).                                    */
/* ------------------------------------------------------------------ */

/* offset = floor(VCO * 2^21 / 54 MHz), truncated, in 64-bit arithmetic.
 * Max numerator 12e9 * 2^21 ~ 2.5e16 fits a uint64_t. */
inline constexpr uint32_t rm_offset(uint64_t vco_hz) noexcept {
    return static_cast<uint32_t>((vco_hz << 21) / 54000000ULL);
}
/* Register word: bit 31 = offset-only mode, bits 30:0 = offset. */
inline constexpr uint32_t rm_offset_register(uint32_t offset) noexcept {
    return 0x80000000u | (offset & 0x7FFFFFFFu);
}

/* ------------------------------------------------------------------ */
/* PHY constants and lane drive (spec 6.4).                           */
/* ------------------------------------------------------------------ */

/* Nine PLL tuning words, PHY offsets 0x060..0x080, in order (spec 6.4). */
inline constexpr uint32_t kPllTuningWords[9] = {0x810C6000u, 0x00B8C451u, 0x46402E31u,
                                                0x00B8C005u, 0x42410261u, 0xCC021001u,
                                                0xC8301C80u, 0xB0804444u, 0xF80F8000u};

/* PHY run values (spec 5.5). */
inline constexpr uint32_t kPhyReferenceClock = 0x2036u; /* bit 13 CMOS reference select; 54 MHz */
inline constexpr uint32_t kPhyPostDividerRun = 0x09u;   /* clock-0 source select 2, K divider 1 */
inline constexpr uint32_t kPhyPostDividerOff = 0x10u;   /* bypass */
inline constexpr uint32_t kPhyPowerUpRun = 0x1CFu; /* bandgap + LDO + bias + clock lane + data lanes 0..2 */
inline constexpr uint32_t kPhyVcoDividerEnable = 0x400u; /* bit 10 of the VCO divider register */

struct LaneDrive {
    uint32_t data;  /* written to data lanes 0/1/2 */
    uint32_t clock; /* written to the clock lane */
};

/* Lane drive depends on the pixel clock band (spec 6.4). Low: <= 222 MHz;
 * Mid: 222 MHz + 1 .. 297 MHz; High: > 297 MHz. */
inline constexpr LaneDrive lane_drive(uint32_t pclk_hz) noexcept {
    if (pclk_hz <= 222000000u) return LaneDrive{0x80828700u, 0x80828700u};
    if (pclk_hz <= 297000000u) return LaneDrive{0xC0870000u, 0xC0870800u};
    return LaneDrive{0x848F8700u, 0x849F8F00u};
}

/* ------------------------------------------------------------------ */
/* TMDS word select and scrambling (spec 6.5).                        */
/* ------------------------------------------------------------------ */

/* Deliberate asymmetry at exactly 340 MHz (quirk 2, spec 15): the word select
 * switches at >= 340 MHz but scrambling switches at > 340 MHz. */
inline constexpr uint32_t tmds_word_select(uint32_t pclk_hz) noexcept {
    return (pclk_hz >= 340000000u) ? 3u : 0u;
}

inline constexpr uint8_t kScdcEnableByte = 0x03u; /* bit 0 scrambling, bit 1 = 1/40 TMDS clock */
inline constexpr uint8_t kScdcDisableByte = 0x00u;

/* Scrambling + 1/40 clock ratio needed: pclk > 340 MHz, applied only if the
 * sink supports SCDC (spec 6.5). */
inline constexpr bool scrambling_needed(uint32_t pclk_hz, bool scdc_supported) noexcept {
    return pclk_hz > 340000000u && scdc_supported;
}

/* ------------------------------------------------------------------ */
/* Firmware clock selection (spec 6.6).                               */
/* ------------------------------------------------------------------ */

inline constexpr uint32_t kHsmFloorHz = 120000000u;

struct FwClockChoice {
    uint32_t hsm_hz; /* mailbox clock 13, HDMI state machine */
    uint32_t bvb_hz; /* mailbox clock 14, HDMI pixel BVB */
};

/* M = max(P[0], P[1]). HSM = floor(M*101/100) in 64-bit, floored at 120 MHz,
 * then capped at the firmware maximum for clock 13 when one is known, non-zero
 * and below H. BVB: 300 MHz above 297 MHz, else 150 MHz above 148.5 MHz, else
 * 75 MHz. */
inline constexpr FwClockChoice firmware_clocks(uint32_t p0, uint32_t p1, bool have_max13,
                                               uint32_t max13) noexcept {
    const uint32_t m = (p0 > p1) ? p0 : p1;
    uint64_t h = static_cast<uint64_t>(m) * 101ULL / 100ULL; /* 64-bit product */
    if (h < kHsmFloorHz) h = kHsmFloorHz;
    if (have_max13 && max13 != 0u && h > max13) h = max13;
    FwClockChoice c;
    c.hsm_hz = static_cast<uint32_t>(h);
    if (m > 297000000u)
        c.bvb_hz = 300000000u;
    else if (m > 148500000u)
        c.bvb_hz = 150000000u;
    else
        c.bvb_hz = 75000000u;
    return c;
}

/* HVS core clock (spec 6.6, clock 16): if the firmware maximum can be read and
 * is >= 500 MHz, request exactly that maximum; otherwise do not change it. */
inline constexpr bool hvs_max_clock(uint32_t max_hz) noexcept {
    return max_hz >= 500000000u;
}

/* ------------------------------------------------------------------ */
/* HDMI core timing words (spec 6.7). Masks are applied as written: an */
/* out-of-range value is silently truncated, never rejected.          */
/* ------------------------------------------------------------------ */

inline constexpr uint32_t hdmi_horza(const Timing &t) noexcept {
    const uint32_t w = (static_cast<uint32_t>(t.h_fp) & 0x1FFFu) << 16;
    const uint32_t vp = v_sync_positive(t) ? (1u << 15) : 0u;
    const uint32_t hp = h_sync_positive(t) ? (1u << 14) : 0u;
    return w | vp | hp | (static_cast<uint32_t>(t.width) & 0x3FFFu);
}
inline constexpr uint32_t hdmi_horzb(const Timing &t) noexcept {
    return ((horiz_back_porch(t) & 0x7FFu) << 16) | (t.h_sw & 0x7FFu);
}
inline constexpr uint32_t hdmi_verta(const Timing &t) noexcept {
    return ((static_cast<uint32_t>(t.v_sw) & 0x1Fu) << 24) | ((static_cast<uint32_t>(t.v_fp) & 0x7Fu) << 16) |
           (static_cast<uint32_t>(t.height) & 0x1FFFu);
}
/* VERTB0: back porch lines, vsync pixel offset 0. */
inline constexpr uint32_t hdmi_vertb0(const Timing &t) noexcept {
    return vert_back_porch(t) & 0x1FFu;
}
/* VERTB1: vsync pixel offset = floor(h_total/2), plus back porch lines. */
inline constexpr uint32_t hdmi_vertb1(const Timing &t) noexcept {
    return (((h_total_pixels(t) / 2ULL) & 0x3FFFu) << 16) | (vert_back_porch(t) & 0x1FFu);
}

/* ------------------------------------------------------------------ */
/* PixelValve timing words (spec 6.8).                                */
/* ------------------------------------------------------------------ */

inline constexpr uint32_t pv_horiza(const Timing &t) noexcept {
    return ((horiz_back_porch(t) & 0xFFFFu) << 16) | (t.h_sw & 0xFFFFu);
}
inline constexpr uint32_t pv_horzb(const Timing &t) noexcept {
    return ((static_cast<uint32_t>(t.h_fp) & 0xFFFFu) << 16) | (static_cast<uint32_t>(t.width) & 0xFFFFu);
}
inline constexpr uint32_t pv_vertra(const Timing &t) noexcept {
    return ((vert_back_porch(t) & 0xFFFFu) << 16) | (t.v_sw & 0xFFFFu);
}
inline constexpr uint32_t pv_vertb(const Timing &t) noexcept {
    return ((static_cast<uint32_t>(t.v_fp) & 0xFFFFu) << 16) | (static_cast<uint32_t>(t.height) & 0xFFFFu);
}

/* Fixed PixelValve words (spec 6.8). FIFO level 46 comes from the 64-entry FIFO
 * minus 3 x 6 entries of HVS latency; format, repetition and clock-select are 0.
 * Odd-timing mode (bit 29) is required on this SoC at one pixel per clock. */
inline constexpr uint32_t kPvVerticalControlInitial = 0x20000002u; /* odd timing + continuous, video off */
inline constexpr uint32_t kPvControlProgrammed = 0x00177002u;      /* programmed, FIFO level 46, video off */
inline constexpr uint32_t kPvControlEnabled = 0x00177003u;         /* programmed value with bit 0 set */
inline constexpr uint32_t kPvMuxConfig = 0x20u;                    /* RGB pixel mux mode 8 = no swap */
inline constexpr uint32_t kPvPipeInit = 0x111u;                    /* init width/idle 1, init enable */

/* ------------------------------------------------------------------ */
/* HVS primary-plane descriptor (spec 6.9).                           */
/* ------------------------------------------------------------------ */

/* Single unscaled ("unity") plane: 1:1, full-screen, opaque, linear 32-bit BGRA
 * pixels (blue in the least significant byte). C0 puts the fixed-alpha selection
 * in word 2 bits 31:30; D0 moves it into word 0 bits 19:18 and requires word 2
 * bits 31:30 to be 0. Everything else is identical. */
struct HvsPlaneDescriptor {
    uint32_t words[8];
    uint32_t control0; /* HVS channel control 0, enable value */
};

inline constexpr uint32_t kHvsFmtMask = 31u;
inline constexpr uint32_t kHvsFmtBgra8888 = 7u;
inline constexpr uint32_t kHvsFmtBgrx1010102 = 16u;

inline constexpr HvsPlaneDescriptor hvs_primary_descriptor(bool d0, uint32_t port, uint32_t width,
                                                           uint32_t height, uint64_t fb_pa,
                                                           uint32_t fb_stride,
                                                           bool ten_bits = false) noexcept {
    HvsPlaneDescriptor d;
    /* Word 0 (plane control): end marker 0, valid 1, 9 words until next control
     * word, linear addressing, unity (no scaling), B,G,R,A component order,
     * 32-bit BGRA8888 (7) or BGRX1010102 (16) pixel format. Alpha-mask mode: 0 on C0, 3 on D0. */
    d.words[0] = (d0 ? 0x490CC000u : 0x4900C000u) | (ten_bits ? kHvsFmtBgrx1010102 : kHvsFmtBgra8888);
    /* Word 1 (position): all zero. */
    d.words[1] = 0x00000000u;
    /* Word 2 (blend control): fixed alpha 0xFFF (opaque); premultiplied, mix and
     * (on C0) alpha mode 1. On D0 bits 31:30 MUST be 0. */
    d.words[2] = d0 ? 0x0000FFF0u : 0x4000FFF0u;
    /* Word 3 (source size): lines-1 and width-1, unmasked; legal sizes fit. */
    d.words[3] = ((height - 1u) << 16) | (width - 1u);
    /* Word 4 (context): hardware scratch, MUST be this pattern. */
    d.words[4] = 0xC0C0C0C0u;
    /* Word 5 (pointer 0 control): no vertical flip; line-buffer (UPM) base 0 for
     * port 0 and 256 for port 1; UPM handle port+1; UPM buffer size 0 (2 lines);
     * physical address bits 39:32. */
    const uint32_t upm_base = (port == 1u) ? 256u : 0u;
    d.words[5] = (upm_base << 16) | ((port + 1u) << 10) | (static_cast<uint32_t>(fb_pa >> 32) & 0xFFu);
    /* Word 6 (pointer 0 address): physical address bits 31:0. */
    d.words[6] = static_cast<uint32_t>(fb_pa & 0xFFFFFFFFULL);
    /* Word 7 (pointer 0 pitch): line pitch in bytes in bits 16:0. */
    d.words[7] = fb_stride & 0x1FFFFu;
    /* HVS channel control 0 enable value: channel enable, frame width-1 and
     * frame lines-1. */
    d.control0 = 0x80000000u | (((width - 1u) & 0x1FFFu) << 16) | ((height - 1u) & 0x1FFFu);
    return d;
}

/* Per-channel HVS register offsets (spec 5.10). The layout differs between C0
 * (0x53) and D0 (0x54) steppings; `ch` is 0, 1 or 2. */
struct HvsChannelOffsets {
    uint32_t control0;
    uint32_t control1;
    uint32_t list_head;   /* writable list head pointer */
    uint32_t cob_window;  /* composite output buffer window */
    uint32_t status;      /* includes the frame counter, read by the caller */
    uint32_t active_list; /* latched, read-only */
};

inline constexpr HvsChannelOffsets hvs_channel_offsets(bool d0, uint32_t ch) noexcept {
    if (d0) {
        const uint32_t base = 0x100u + 0x40u * ch;
        return HvsChannelOffsets{base,          base + 0x004u, base + 0x010u,
                                 base + 0x014u, base + 0x018u, base + 0x01Cu};
    }
    const uint32_t base = 0x030u + 0x020u * ch;
    return HvsChannelOffsets{base, base + 0x004u, base + 0x00Cu, base + 0x010u, base + 0x014u, base + 0x018u};
}

/* HVS global registers (spec 5.10). */
inline constexpr uint32_t kHvsVersionOffset = 0x000u;           /* bits 7:0 = id, 0x53 = C0, 0x54 = D0 */
inline constexpr uint32_t kHvsGlobalControlOffset = 0x020u;     /* bit 31 enable */
inline constexpr uint32_t kHvsGlobalControlValue = 0x802000F0u; /* enable, 8 prefetch, 15 requests */
inline constexpr uint32_t kHvsIdC0 = 0x53u;
inline constexpr uint32_t kHvsIdD0 = 0x54u;
inline constexpr uint32_t kHvsListMemoryOffset = 0x4000u; /* display-list memory, 4096 words */

/* COB windows for the one-time HVS global setup (spec 11.6): a 4-line,
 * 3840-pixel allocation per channel with 16-unit guard gaps. */
inline constexpr uint32_t kCobWindowChannel2 = 0x0F000000u; /* base 0, top 3840 */
inline constexpr uint32_t kCobWindowChannel1 = 0x4B000F10u; /* base 3856, top 19200 */
inline constexpr uint32_t kCobWindowChannel0 = 0x87004B10u; /* base 19216, top 34560 */

/* Display-list memory: word n (0 <= n < 4096) lives at HVS offset 0x4000 + 4n.
 * The slot is a 12-bit word index; higher bits are masked off. */
inline constexpr uint32_t hvs_list_word_offset(uint32_t slot) noexcept {
    return kHvsListMemoryOffset + 4u * (slot & 0xFFFu);
}

/* ------------------------------------------------------------------ */
/* AVI InfoFrame (spec 6.10).                                         */
/* ------------------------------------------------------------------ */

struct AviInfoFrame {
    uint8_t bytes[17];
    uint32_t slot_words[9]; /* packed words 0..5 plus three zero words 6..8 */
};

/* Build the 17-byte AVI InfoFrame and its packet-RAM packing. The 17 bytes are
 * taken in three groups of 7; each group becomes two words (first word holds the
 * group's bytes 0,1,2 in bits 7:0,15:8,23:16 with bits 31:24 zero; second word
 * holds bytes 3,4,5,6). Words 6..8 are always zero. All 17 bytes sum to 0 mod 256. */
inline constexpr AviInfoFrame avi_infoframe(uint32_t vic, uint32_t width, uint32_t height,
                                            bool bt2020 = false) noexcept {
    uint8_t b[17] = {};
    b[0] = 0x82u; /* InfoFrame type AVI */
    b[1] = 0x02u; /* version 2 */
    b[2] = 0x0Du; /* payload length 13 */
    /* B[3] checksum, filled below. */
    /* B[4] PB1: RGB, no active-format/bar/scan info. */
    uint32_t ar = 0; /* picture aspect, bits 5:4 */
    if (static_cast<uint64_t>(width) * 3ULL == static_cast<uint64_t>(height) * 4ULL)
        ar = 0x10u; /* 4:3 */
    else if (static_cast<uint64_t>(width) * 9ULL == static_cast<uint64_t>(height) * 16ULL)
        ar = 0x20u;                          /* 16:9 */
    b[5] = static_cast<uint8_t>(ar | 0x08u); /* active-format aspect = 8 ("same as picture") */
    /* B[6] PB3: RGB quantisation range bits 3:2 = 2 (full range), nothing else. */
    b[6] = 0x08u;
    /* B[7] PB4: VIC when it fits the 7-bit field. */
    b[7] = (vic <= 127u) ? static_cast<uint8_t>(vic) : static_cast<uint8_t>(0);
    if (bt2020) { /* extended colorimetry, BT.2020 RGB */
        b[5] |= 0xC0u;
        b[6] |= 0x60u;
    }
    /* B[8..16] stay zero. Checksum: with B[3] = 0, B[3] = (256 - S) mod 256. */
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 17u; ++i)
        sum += b[i];
    b[3] = static_cast<uint8_t>((0x100u - (sum & 0xFFu)) & 0xFFu);

    AviInfoFrame frame;
    for (uint32_t i = 0; i < 17u; ++i)
        frame.bytes[i] = b[i];
    for (uint32_t g = 0; g < 3u; ++g) {
        uint32_t first = 0, second = 0;
        for (uint32_t i = 0; i < 3u; ++i) {
            const uint32_t idx = g * 7u + i;
            first |= static_cast<uint32_t>(idx < 17u ? b[idx] : 0u) << (8u * i);
        }
        for (uint32_t i = 0; i < 4u; ++i) {
            const uint32_t idx = g * 7u + 3u + i;
            second |= static_cast<uint32_t>(idx < 17u ? b[idx] : 0u) << (8u * i);
        }
        frame.slot_words[2u * g] = first;
        frame.slot_words[2u * g + 1u] = second;
    }
    frame.slot_words[6u] = 0;
    frame.slot_words[7u] = 0;
    frame.slot_words[8u] = 0;
    return frame;
}

/* The AVI InfoFrame lives in packet-RAM slot 2 (InfoFrame type 0x82 minus 0x80),
 * i.e. slot 2 starts at packet-RAM offset 2 * 0x24 = 0x48 (spec 5.7). */
inline constexpr uint32_t kAviSlotNumber = 0x82u - 0x80u;                     /* = 2 */
inline constexpr uint32_t kPacketSlotBytes = 0x24u;                           /* 9 words per slot */
inline constexpr uint32_t kAviSlotOffset = kAviSlotNumber * kPacketSlotBytes; /* = 0x48 */
inline constexpr uint32_t kHdrSlotNumber = 0x87u - 0x80u;                     /* = 7 */
inline constexpr uint32_t kHdrSlotOffset = kHdrSlotNumber * kPacketSlotBytes; /* = 0xFC */

/* ------------------------------------------------------------------ */
/* CSC selection (spec 6.11) and DVP interface words.                 */
/* ------------------------------------------------------------------ */

/* Exactly one output encoding: RGB full range (0-255), unity matrix. Coefficient
 * format is fixed point, 0x2000 = 1.0. The AVI InfoFrame always declares RGB full
 * range, even for CTA VICs where sinks default to limited range (quirk, 6.11). */
inline constexpr uint32_t kCscRow1Coeffs12 = 0x00002000u; /* R1C1 = 1.0, R1C2 = 0 */
inline constexpr uint32_t kCscRow1Coeffs34 = 0x00000000u; /* R1C3 = 0, R1 offset = 0 */
inline constexpr uint32_t kCscRow2Coeffs12 = 0x20000000u; /* R2C1 = 0, R2C2 = 1.0 */
inline constexpr uint32_t kCscRow2Coeffs34 = 0x00000000u; /* R2C3 = 0, R2 offset = 0 */
inline constexpr uint32_t kCscRow3Coeffs12 = 0x00000000u; /* R3C1 = 0, R3C2 = 0 */
inline constexpr uint32_t kCscRow3Coeffs34 = 0x00002000u; /* R3C3 = 1.0, R3 offset = 0 */
inline constexpr uint32_t kCscChannelControl = 0x00000000u;
inline constexpr uint32_t kCscControl = 0x00000007u; /* CSC enable + custom matrix mode */
inline constexpr uint32_t kDvpVideoInterfaceConfig = 0x00000000u;
inline constexpr uint32_t kDvpVideoInterfaceXbar = 0x00354021u; /* component routing for RGB output */

/* ------------------------------------------------------------------ */
/* Video control value at enable (spec 6.12).                         */
/* ------------------------------------------------------------------ */

/* Video-control bits (spec 5.1). */
inline constexpr uint32_t kVidEnable = 1u << 31; /* never cleared once set (erratum) */
inline constexpr uint32_t kVidUnderflowEnable = 1u << 30;
inline constexpr uint32_t kVidFrameCounterReset = 1u << 29;
inline constexpr uint32_t kVidVsyncLow = 1u << 28;      /* vertical sync active-low */
inline constexpr uint32_t kVidHsyncLow = 1u << 27;      /* horizontal sync active-low */
inline constexpr uint32_t kVidClrRgb = 1u << 23;        /* RGB clear control */
inline constexpr uint32_t kVidBlankPixel = 1u << 18;    /* blank pixel output */
inline constexpr uint32_t kVidBlankInsertEn = 1u << 16; /* blanking insertion enable */

/* Start from the current register value R: clear bits 28/27; set bits 31, 30, 29,
 * 23, 16; set bit 28 if vpos is false, bit 27 if hpos is false. Bit 18 keeps
 * whatever R had (1 after disable_port). The caller writes V, then V with bit 18
 * cleared. */
inline constexpr uint32_t video_control_value(uint32_t r, bool hpos, bool vpos) noexcept {
    uint32_t v = r & ~(kVidVsyncLow | kVidHsyncLow); /* step 1 */
    v |= kVidEnable | kVidUnderflowEnable | kVidFrameCounterReset | kVidClrRgb | kVidBlankInsertEn;
    if (!vpos) v |= kVidVsyncLow; /* step 3 */
    if (!hpos) v |= kVidHsyncLow; /* step 4 */
    return v;
}

} // namespace malum::hdmi_kms::calc