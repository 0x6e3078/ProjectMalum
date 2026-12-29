// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
#pragma once
/* Pure computations for the BCM2712 HDMI audio driver (spec section 16 unit-testable surface).
 *
 * Everything here is constexpr, integer-only, and free of any hardware or KPI dependency so the
 * host test in tests/test_calc.cpp can exercise every spec section 16 vector on a normal PC.
 * Each function cites the spec section it implements. */

#include <stddef.h>
#include <stdint.h>

#include "firmware_fdt.hpp" /* firmware::Tree / FdtValue only depend on <stddef>/<stdint>. The
                             * include must stay at file scope: included from inside this
                             * namespace it would nest malum::firmware one level too deep, and
                             * #pragma once would then hide it from every other file. */

namespace malum::hdmi_audio::calc {

/* ------------------------------------------------------------------ */
/* Section 6.4: supported-rate table.                                   */
/* ------------------------------------------------------------------ */

struct rate_info {
    uint32_t hz;           /* sample rate in Hz */
    uint8_t cta_bit;       /* CTA-861 short-audio-descriptor rate bitmask index (spec 6.4) */
    uint8_t mai_rate_code; /* HDMI_MAI_FMT[15:8] MAI sample-rate code (spec 6.4) */
    uint8_t iec_fs_code;   /* IEC 60958-3 byte 3 [3:0] sampling-frequency code (spec 6.4) */
    uint32_t hdmi_n;       /* HDMI 1.4b recommended ACR N (spec 6.4 / 11.4) */
    uint32_t div_num;      /* numerator N of the exact 108 MHz / fs rational (spec 6.3) */
    uint32_t div_den;      /* denominator M (1 <= M <= 256) */
    uint32_t smp_value;    /* expected HDMI_MAI_SMP register word: (N << 8) | (M - 1) */
};

inline constexpr rate_info kRates[7] = {
    /* hz      cta mai iec   N      num    den  smp          */
    {32000u, 0u, 7u, 0x3u, 4096u, 3375u, 1u, 0x000D2F00u},      /* spec 6.4 row 1 */
    {44100u, 1u, 8u, 0x0u, 6272u, 120000u, 49u, 0x01D4C030u},   /* spec 6.4 row 2 */
    {48000u, 2u, 9u, 0x2u, 6144u, 2250u, 1u, 0x0008CA00u},      /* spec 6.4 row 3 */
    {88200u, 3u, 11u, 0x8u, 12544u, 60000u, 49u, 0x00EA6030u},  /* spec 6.4 row 4 */
    {96000u, 4u, 12u, 0xAu, 12288u, 1125u, 1u, 0x00046500u},    /* spec 6.4 row 5 */
    {176400u, 5u, 14u, 0xCu, 25088u, 30000u, 49u, 0x00753030u}, /* spec 6.4 row 6 */
    {192000u, 6u, 15u, 0xEu, 24576u, 1125u, 2u, 0x00046501u},   /* spec 6.4 row 7 */
};

inline constexpr size_t kRateCount = 7u;

/* The MAI audio reference clock: 108 MHz (spec 6.1). */
inline constexpr uint32_t kMaiRefClockHz = 108000000u;

/* Find the table row for a sample rate; nullptr when unsupported (spec 6.4). */
inline constexpr const rate_info *find_rate(uint32_t hz) noexcept {
    for (size_t i = 0; i < kRateCount; ++i)
        if (kRates[i].hz == hz) return &kRates[i];
    return nullptr;
}

inline constexpr uint32_t gcd_u32(uint32_t a, uint32_t b) noexcept {
    while (b != 0u) {
        const uint32_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* HDMI_MAI_SMP for a sample rate computed from the spec 6.3 formula: reduce 108 MHz / fs to an
 * exact rational N/M and pack (N << 8) | (M - 1). Returns 0 for a rate with no table row. */
inline constexpr uint32_t smp_register_value(uint32_t hz) noexcept {
    const rate_info *ri = find_rate(hz);
    if (!ri) return 0u;
    const uint32_t g = gcd_u32(kMaiRefClockHz, hz);
    if (g == 0u) return 0u;
    const uint32_t n = kMaiRefClockHz / g;
    const uint32_t m = hz / g;
    if (n == 0u || n > 0xFFFFFFu || m == 0u || m > 256u) return 0u;
    return (n << 8) | (m - 1u);
}

/* True when the CTA-861 rate bitmask (spec 12.1) advertises this sample rate. */
inline constexpr bool rate_in_mask(uint32_t rate_mask, uint32_t hz) noexcept {
    const rate_info *ri = find_rate(hz);
    return ri && ((rate_mask >> ri->cta_bit) & 1u) != 0u;
}

/* Default sample-rate selection (spec 12.1 step 5): prefer 48 kHz when the sink supports it,
 * otherwise fall back in this documented order: 48k, 44.1k, 32k, 96k, 88.2k, 176.4k, 192k.
 * Returns 0 when the mask advertises nothing. */
inline constexpr uint32_t preferred_rate(uint32_t rate_mask) noexcept {
    constexpr uint8_t kPreferenceOrder[7] = {2u, 1u, 0u, 4u, 3u, 5u, 6u}; /* cta_bit order */
    for (size_t i = 0; i < kRateCount; ++i) {
        const rate_info *ri = &kRates[kPreferenceOrder[i]];
        if ((rate_mask >> ri->cta_bit) & 1u) return ri->hz;
    }
    return 0u;
}

/* ------------------------------------------------------------------ */
/* Section 4.1 / 5.2: HD / MAI shared-block addressing and the          */
/* HDMI_MAI_FMT word.                                                  */
/* ------------------------------------------------------------------ */

/* Spec 4.1: both HDMI ports share one HD / MAI block mapping, and inside it each port owns
 * a 0x14-byte MAI register window: +0x10 for HDMI0, +0x30 for HDMI1. Every HDMI_MAI_*
 * offset of the spec 5.2 table is relative to the port's window, not to the block base —
 * applying a 5.2 offset to the block base lands one window early (block base + 0x10 is
 * HDMI0's window base, i.e. the real HDMI_MAI_CTL). */
inline constexpr uint64_t kHdMaiBlockBase = 0x107C720000ULL; /* spec 4.1: HD / MAI shared block */
inline constexpr uint64_t kMaiWindowHdmi0 = 0x10ULL;         /* spec 4.1: HDMI0 MAI window offset */
inline constexpr uint64_t kMaiWindowHdmi1 = 0x30ULL;         /* spec 4.1: HDMI1 MAI window offset */
inline constexpr uint64_t kMaiWindowSize = 0x14ULL;          /* spec 4.1: window size, 5 x 32-bit registers */

/* MAI register address for `port`: block base + the port's window offset + the register's
 * spec 5.2 offset. Returns 0 for port >= 2 (no window). */
inline constexpr uint64_t mai_reg_addr(uint32_t port, uint32_t reg) noexcept {
    uint64_t window;
    switch (port) {
    case 0u:
        window = kMaiWindowHdmi0;
        break;
    case 1u:
        window = kMaiWindowHdmi1;
        break;
    default:
        return 0u;
    }
    return kHdMaiBlockBase + window + reg;
}

/* The HDMI_MAI_FMT word for a sample rate (spec 5.2 / 6.2 / 6.4): AUDIO_FORMAT = 2 (LPCM)
 * in bits [23:16], the spec 6.4 MAI rate code in bits [15:8], every other bit clear.
 * Returns 0 for a rate with no table row. */
inline constexpr uint32_t fmt_register_value(uint32_t hz) noexcept {
    const rate_info *ri = find_rate(hz);
    if (!ri) return 0u;
    return (2u << 16) | (static_cast<uint32_t>(ri->mai_rate_code) << 8);
}

/* ------------------------------------------------------------------ */
/* Section 11.4: Audio Clock Regeneration N and CTS.                    */
/* ------------------------------------------------------------------ */

/* CTS = floor((f_TMDS * N + 64 * fs) / (128 * fs)), 64-bit integer arithmetic (spec 11.4). */
inline constexpr uint64_t acr_cts(uint64_t tmds_hz, uint32_t fs_hz, uint32_t n) noexcept {
    if (fs_hz == 0u) return 0u;
    return (tmds_hz * static_cast<uint64_t>(n) + 64ULL * fs_hz) / (128ULL * fs_hz);
}

/* ACR N for a TMDS clock (spec 11.4). The recommended N of the rate table stays whenever its rounded CTS
 * reproduces the sample rate to 0.2 ppm. The 1000/1001 video clocks do not divide evenly: at 148.35 MHz
 * the recommended 6144 leaves a 2.4 ppm error at 48 kHz, which the sink sees as a slow drift between
 * its regenerated clock and the samples it receives. There the nearest N within the HDMI limits
 * (128 fs / 1500 <= N <= 128 fs / 300) whose CTS is exact enough is used, or the best one found. The ACR
 * block wants N to be a multiple of 128, as every recommended value is. */
inline constexpr uint32_t kCtsLimit = 1u << 20; /* CTS and N are 20-bit fields */
inline constexpr uint32_t kAcrNStep = 128u;

inline constexpr uint32_t pick_acr_n(uint64_t tmds_hz, uint32_t fs_hz, uint32_t recommended) noexcept {
    if (tmds_hz == 0u || fs_hz == 0u || recommended == 0u) return recommended;
    const uint64_t unit = 128ULL * fs_hz;
    const uint32_t lo = static_cast<uint32_t>((unit + 1499u) / 1500u);
    const uint32_t hi = static_cast<uint32_t>(unit / 300u);
    uint32_t best = recommended;
    uint64_t best_dist = ~0ULL;
    for (uint32_t step = 0u; step <= hi - lo; step += kAcrNStep) {
        for (uint32_t side = 0u; side < (step ? 2u : 1u); ++side) {
            if (side == 0u ? recommended + step > hi : recommended < lo + step) continue;
            const uint32_t n = side == 0u ? recommended + step : recommended - step;
            const uint64_t product = tmds_hz * n;
            const uint64_t rem = product % unit;
            const uint64_t dist = rem <= unit - rem ? rem : unit - rem;
            if (acr_cts(tmds_hz, fs_hz, n) >= kCtsLimit) continue;
            if (dist * 5000000ULL <= product) return n; /* within 0.2 ppm */
            /* relative error dist / product: compare dist_a / n_a with dist_b / n_b */
            if (best_dist == ~0ULL || dist * best < best_dist * n) {
                best = n;
                best_dist = dist;
            }
        }
    }
    return best;
}

/* ------------------------------------------------------------------ */
/* Section 11.1 / 11.2: TMDS character clock recovery from PHY and      */
/* Rate Manager readback registers.                                      */
/* ------------------------------------------------------------------ */

struct phy_rm_readback {
    uint32_t refclk;     /* HDMI_TX_PHY_PLL_REFCLK (spec 5.5) */
    uint32_t post_kdiv;  /* HDMI_TX_PHY_PLL_POST_KDIV (spec 5.5) */
    uint32_t vcoclk_div; /* HDMI_TX_PHY_PLL_VCOCLK_DIV (spec 5.5) */
    uint32_t rm_offset;  /* HDMI_RM_OFFSET (spec 5.6) */
};

/* Field-meaning validity checks plus the 9.22 fixed-point VCO computation (spec 11.1/11.2).
 * Returns the VCO frequency in Hz, or 0 when any field-meaning or VCO-window check fails. */
inline constexpr uint64_t recover_vco_hz(const phy_rm_readback &rb) noexcept {
    /* REFCLK_SEL_CMOS (bit 13) must be 1 and REFFRQ ([9:0]) must be 54 MHz (spec 11.2 item 1). */
    if (!((rb.refclk >> 13) & 1u)) return 0u;
    const uint32_t reffrq = rb.refclk & 0x3FFu;
    if (reffrq != 54u) return 0u;
    /* OFFSET_ONLY (bit 31) must be 1: static offset mode (spec 11.2 item 4). */
    if (!(rb.rm_offset >> 31)) return 0u;
    const uint64_t offset = rb.rm_offset & 0x7FFFFFFFu;
    /* f_VCO = OFFSET * 2 * f_ref / 2^22 (spec 11.1). */
    const uint64_t vco_hz = (offset * 2ULL * (static_cast<uint64_t>(reffrq) * 1000000ULL)) >> 22;
    /* VC6 PLL operating window with +/-100 Hz rounding tolerance (spec 11.2 item 5). */
    if (vco_hz < 7999999900ULL || vco_hz > 12000000100ULL) return 0u;
    return vco_hz;
}

/* Recover the live TMDS character rate in Hz; 0 when any readback check fails (spec 11.1-11.3). */
inline constexpr uint64_t recover_tmds_hz(const phy_rm_readback &rb) noexcept {
    /* BYPASS_EN (bit 4) must be 0, KDIV ([1:0]) must be 1, CLK0_SEL ([3:2]) must be 2
     * (spec 11.2 item 2). */
    if ((rb.post_kdiv >> 4) & 1u) return 0u;
    if ((rb.post_kdiv & 3u) != 1u) return 0u;
    if (((rb.post_kdiv >> 2) & 3u) != 2u) return 0u;
    /* VCODIV_EN (bit 10) must be 1 and VCODIV ([9:0]) must be >= 1 (spec 11.2 item 3). */
    if (!(rb.vcoclk_div >> 10) || (rb.vcoclk_div & 0x3FFu) == 0u) return 0u;
    const uint64_t vco_hz = recover_vco_hz(rb);
    if (vco_hz == 0u) return 0u;
    const uint64_t vcodiv = rb.vcoclk_div & 0x3FFu;
    /* f_TMDS = f_VCO / (10 * VCODIV), rounded to nearest Hz in 64-bit integer arithmetic
     * (spec 11.1): add half the denominator before dividing. */
    const uint64_t den = 10ULL * vcodiv * (1ULL << 22);
    const uint64_t half = den >> 1;
    const uint64_t tmds = (vco_hz * (1ULL << 22) + half) / den;
    /* HDMI TMDS character-rate bounds (spec 11.2 item 5). */
    if (tmds < 25000000ULL || tmds > 600000000ULL) return 0u;
    return tmds;
}

/* ------------------------------------------------------------------ */
/* Section 10.2 / 10.3: IEC 60958 consumer subframes.                   */
/* ------------------------------------------------------------------ */

/* Channel-status byte for frame `frame` of the 24-byte consumer channel-status block (spec 10.3).
 * fs_code is the IEC 60958-3 sampling-frequency code (spec 6.4), `bits` the sample size (spec 19.A item 1). */
inline constexpr uint8_t channel_status_byte(uint32_t frame, uint8_t fs_code, uint32_t bits = 16u) noexcept {
    switch ((frame / 8u) & 0x1Fu) {
    case 0u:
        return 0x04u; /* consumer, LPCM, copy permitted, no pre-emphasis, mode 0 */
    case 3u:
        return fs_code & 0xFu; /* sampling frequency, clock accuracy Level II */
    case 4u:
        return bits == 24u ? 0x0Bu : bits == 20u ? 0x0Au : 0x02u; /* 24 of 24, 20 of 20, 16 of 20 bit */
    default:
        return 0x00u; /* bytes 1, 2 and 5..23 are zero */
    }
}

/* C bit of the subframe for frame `frame`: bit (frame % 8) of the channel-status byte
 * (spec 10.2 bit [30]). */
inline constexpr uint32_t subframe_c_bit(uint32_t frame, uint8_t fs_code, uint32_t bits = 16u) noexcept {
    return (channel_status_byte(frame, fs_code, bits) >> (frame % 8u)) & 1u;
}

/* 4-bit preamble code (spec 10.2 bits [3:0]): B (block start) on channel 0 frame 0 of each
 * 192-frame block, M on other channel-0 frames, W on every other channel (spec 19.E item 2, set P). */
inline constexpr uint32_t subframe_preamble(uint32_t frame, uint32_t channel) noexcept {
    if (channel != 0u) return 0x4u;              /* W */
    return ((frame % 192u) == 0u) ? 0x8u : 0x2u; /* B: block start, else M: left */
}

/* Full 32-bit IEC 60958 subframe word (spec 10.2): preamble in [3:0], the 24-bit sample slot in [27:4], V=0,
 * U=0, channel-status C in [30], even parity over bits [31:4] in [31] (the preamble is excluded from
 * parity). `slot` is the sample aligned to the top of the slot, so a 16-bit sample leaves [11:4] zero. */
inline constexpr uint32_t subframe_word(int32_t slot, uint32_t frame, uint32_t channel, uint8_t fs_code,
                                        uint32_t bits = 16u) noexcept {
    uint32_t word = subframe_preamble(frame, channel);
    word |= (static_cast<uint32_t>(slot) & 0xFFFFFFu) << 4;
    word |= subframe_c_bit(frame, fs_code, bits) << 30;
    /* Even parity across bits [31:4]: set bit 31 so the popcount of bits [31:4] is even. */
    const uint32_t ones = __builtin_popcount(word >> 4);
    word |= (ones & 1u) << 31;
    return word;
}

/* ------------------------------------------------------------------ */
/* Section 8.1 / 8.2: CTA-861 Audio InfoFrame bytes and Packet RAM      */
/* word packing.                                                        */
/* ------------------------------------------------------------------ */

inline constexpr uint32_t kMaxChannels = 8u;

/* Fill the 14-byte LPCM Audio InfoFrame: HB0=0x84, HB1=0x01, HB2=0x0A, PB0 checksum, PB1 channel count - 1
 * (CT=0), PB4 speaker allocation (0 for stereo, spec 19.D: 0x0B for 5.1, 0x13 for 7.1), the rest 0. */
inline constexpr void audio_infoframe_bytes(uint8_t out[14], uint32_t channels = 2u) noexcept {
    out[0] = 0x84u; /* InfoFrame type: Audio (0x80 + 0x04) */
    out[1] = 0x01u; /* version 1 */
    out[2] = 0x0Au; /* 10 payload bytes */
    out[3] = 0u;    /* checksum, computed below */
    out[4] = static_cast<uint8_t>(channels - 1u);
    for (size_t i = 5; i < 14; ++i)
        out[i] = 0u;
    if (channels > 2u) out[7] = channels == 6u ? 0x0Bu : 0x13u;
    uint32_t sum = out[0] + out[1] + out[2] + out[4];
    for (size_t i = 5; i < 14; ++i)
        sum += out[i];
    out[3] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

/* Pack the InfoFrame into the nine 32-bit Packet RAM words of slot 4, alternating 3/4 bytes
 * (spec 8.2). Words 4-8 must be zero: the hardware transmits the whole slot and non-zero
 * trailing words corrupt the wire checksum. */
inline constexpr void infoframe_packet_words(uint32_t out[9], uint32_t channels = 2u) noexcept {
    uint8_t bytes[14];
    audio_infoframe_bytes(bytes, channels);
    out[0] = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8) |
             (static_cast<uint32_t>(bytes[2]) << 16);
    out[1] = static_cast<uint32_t>(bytes[3]) | (static_cast<uint32_t>(bytes[4]) << 8) |
             (static_cast<uint32_t>(bytes[5]) << 16) | (static_cast<uint32_t>(bytes[6]) << 24);
    out[2] = static_cast<uint32_t>(bytes[7]) | (static_cast<uint32_t>(bytes[8]) << 8) |
             (static_cast<uint32_t>(bytes[9]) << 16);
    out[3] = static_cast<uint32_t>(bytes[10]) | (static_cast<uint32_t>(bytes[11]) << 8) |
             (static_cast<uint32_t>(bytes[12]) << 16) | (static_cast<uint32_t>(bytes[13]) << 24);
    for (size_t i = 4; i < 9; ++i)
        out[i] = 0u; /* PB11..PB27 do not exist in a 14-byte InfoFrame: write zeros */
}

/* ------------------------------------------------------------------ */
/* Section 12.1: EDID CTA-861 short audio descriptor parsing.           */
/* ------------------------------------------------------------------ */

/* One LPCM short audio descriptor as the sink sent it. */
struct lpcm_descriptor {
    uint8_t channels; /* at most this many */
    uint8_t rates;    /* CTA-861 rate bits, kRates[].cta_bit */
    uint8_t sizes;    /* sample size bits: 1 = 16 bit, 2 = 20 bit, 4 = 24 bit (spec 19.A item 2) */
};

/* Speakers of the sink (spec 19.C item 2): the bits of the first payload byte. Bit 3, a second pair behind or
 * beside the listener, is also set by the LS/RS bit of the second byte: the pair moved there between two
 * revisions of CTA-861, and either way it is the surround pair of 5.1. */
inline constexpr uint8_t kSpeakers51 = 0x0Fu; /* FL/FR, LFE, FC, surround pair */
inline constexpr uint8_t kSpeakers71 = 0x4Fu; /* and RLC/RRC */

/* Horizontal timing of a video mode. */
struct line_timing {
    uint16_t clock_10khz, h_total, h_blank;
};

struct lpcm_caps {
    static constexpr uint32_t kMax = 6u;
    lpcm_descriptor list[kMax];
    uint8_t speakers;
    uint32_t count;
    line_timing timings[kMax]; /* of the EDID's detailed timing descriptors */
    uint32_t timing_count;
};

inline constexpr void add_lpcm(lpcm_caps &caps, uint8_t b0, uint8_t b1, uint8_t b2) noexcept {
    if (((b0 >> 3) & 0x0Fu) != 1u || caps.count >= lpcm_caps::kMax) return; /* LPCM only */
    caps.list[caps.count++] = {static_cast<uint8_t>((b0 & 0x07u) + 1u), static_cast<uint8_t>(b1 & 0x7Fu),
                               static_cast<uint8_t>(b2 & 0x07u)};
}

/* The sample formats this driver can put on the wire, the preferred one first. */
struct pcm_format {
    uint8_t channels;
    uint8_t bits;      /* of the sample */
    uint8_t container; /* bits of one sample in the PCM buffer */
    uint8_t size_bit;  /* in lpcm_descriptor::sizes */
};
inline constexpr pcm_format kPcmFormats[] = {
    {2u, 16u, 16u, 1u}, {2u, 20u, 32u, 2u}, {2u, 24u, 32u, 4u}, /* stereo */
    {6u, 16u, 16u, 1u}, {6u, 20u, 32u, 2u}, {6u, 24u, 32u, 4u}, /* 5.1 */
    {8u, 16u, 16u, 1u}, {8u, 20u, 32u, 2u}, {8u, 24u, 32u, 4u}, /* 7.1 */
};
inline constexpr uint32_t kPcmFormatCount = sizeof(kPcmFormats) / sizeof(kPcmFormats[0]);

/* What nobody has seen work on this hardware (spec 19.A item 3, 19.G item 1) stays off until the boot argument
 * malum_hdmi_audio_unproven names it. */
inline constexpr uint32_t kUnprovenWide = 1u; /* 20 and 24 bit: do the low 8 bits reach the sink? */
inline constexpr uint32_t kUnprovenFast = 2u; /* 8 channels at 176.4 and 192 kHz: does the FIFO keep up? */

/* Rates at which the sink takes a format, as CTA-861 bits. A descriptor counts for its own number of channels
 * only: the standard does not say that fewer are fine at the same rates (spec 19.C item 1). */
inline constexpr uint32_t format_rates(const lpcm_caps &caps, const pcm_format &f,
                                       uint32_t unproven) noexcept {
    const uint8_t speakers = f.channels == 8u ? kSpeakers71 : f.channels == 6u ? kSpeakers51 : 0u;
    if ((caps.speakers & speakers) != speakers) return 0u;
    if (f.bits > 16u && !(unproven & kUnprovenWide)) return 0u;
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < caps.count; ++i)
        if (caps.list[i].channels == f.channels && (caps.list[i].sizes & f.size_bit) != 0u)
            mask |= caps.list[i].rates;
    return f.channels == 8u && !(unproven & kUnprovenFast) ? mask & 0x1Fu : mask;
}

/* What to play when the offered rates (per entry of kPcmFormats) may no longer hold what is set: the same if
 * they do, else the same channels and bits at the preferred rate, else the first format there is. hz = 0 when
 * nothing is offered. */
struct format_choice {
    uint32_t format, hz;
};
inline constexpr format_choice keep_format(const uint32_t (&rates)[kPcmFormatCount], uint32_t format,
                                           uint32_t hz) noexcept {
    if (rate_in_mask(rates[format], hz)) return {format, hz};
    for (uint32_t n = 0u; rates[format] == 0u && n < kPcmFormatCount; ++n)
        if (rates[n] != 0u) format = n;
    return {format, preferred_rate(rates[format])};
}

/* macOS orders 5.1 and 7.1 as L R C LFE Ls Rs (Rls Rrs), HDMI has the LFE before the centre (spec 19.D item 2).
 * The word at position `slot` of a frame carries this channel of macOS. */
inline constexpr uint32_t channel_in_slot(uint32_t slot, uint32_t channels) noexcept {
    return channels > 2u && (slot == 2u || slot == 3u) ? slot ^ 1u : slot;
}

/* An EDID detailed timing descriptor: pixel clock in 10 kHz, then the low bytes of the active and blanking
 * width, then their high nibbles. A clock of 0 marks other descriptors. */
inline constexpr void add_timing(lpcm_caps &caps, const uint8_t *d) noexcept {
    const uint32_t clock = d[0] | static_cast<uint32_t>(d[1]) << 8;
    if (clock == 0u || caps.timing_count >= lpcm_caps::kMax) return;
    const uint32_t blank = d[3] | (d[4] & 0x0Fu) << 8, active = d[2] | (d[4] & 0xF0u) << 4;
    caps.timings[caps.timing_count++] = {static_cast<uint16_t>(clock), static_cast<uint16_t>(active + blank),
                                         static_cast<uint16_t>(blank)};
}

/* Has the blanking of the current video mode room for a format (spec 19.H, with the reserve HDMI assumes)?
 * More than 2 channels need a packet per frame, stereo one for 4 frames; ACR and control packets come on top.
 * The mode is known by its clock: from the monitor's own timings, else from the CTA-861 modes. In a mode that is
 * neither, only what every sink takes is allowed, stereo at up to 48 kHz, as it is in all modes. */
inline constexpr uint32_t kIslandOverhead = 74u, kPacketClocks = 32u, kControlPackets = 1500u;
inline constexpr line_timing kCtaTimings[] = {{2520u, 800u, 160u},   {2700u, 858u, 138u},
                                              {7425u, 2200u, 280u},  {14850u, 2200u, 280u},
                                              {29700u, 4400u, 560u}, {59400u, 4400u, 560u}};

inline constexpr bool format_fits(const lpcm_caps &caps, uint64_t tmds_hz, uint32_t channels,
                                  uint32_t hz) noexcept {
    if (channels == 2u && hz <= 48000u) return true;
    const uint64_t need = (channels > 2u ? hz : hz / 4u) + kControlPackets;
    bool known = false;
    const auto check = [&](const line_timing *t, uint32_t count) {
        bool fits = true;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint64_t clock = t[i].clock_10khz * 10000ULL;
            if (tmds_hz + clock / 900u < clock || tmds_hz > clock + clock / 900u) continue; /* 1000/1001 */
            known = true;
            const uint32_t blank = t[i].h_blank < kIslandOverhead ? 0u : t[i].h_blank - kIslandOverhead;
            fits = fits && blank / kPacketClocks * tmds_hz >= need * t[i].h_total;
        }
        return fits;
    };
    const bool own = check(caps.timings, caps.timing_count);
    if (known) return own;
    return check(kCtaTimings, sizeof(kCtaTimings) / sizeof(kCtaTimings[0])) && known;
}

/* Collect the LPCM descriptors of a raw EDID. Nothing is found on any structural failure (spec 12.1): null
 * EDID, length < 256, corrupt base header, bad base or CTA-extension checksum, no usable CTA block. */
inline constexpr lpcm_caps parse_edid_lpcm(const uint8_t *edid, size_t length) noexcept {
    lpcm_caps caps = {};
    if (!edid || length < 256u) return caps;
    /* EDID v1.3/1.4 header: 00 FF FF FF FF FF FF 00 (spec 12.1 step 2). */
    constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (size_t i = 0; i < 8u; ++i)
        if (edid[i] != kHeader[i]) return caps;
    /* Base block checksum: bytes 0..127 sum mod 256 == 0 (spec 12.1 step 3). */
    uint32_t base_sum = 0u;
    for (size_t i = 0; i < 128u; ++i)
        base_sum += edid[i];
    if ((base_sum & 0xFFu) != 0u) return caps;
    for (size_t d = 54u; d < 126u; d += 18u)
        add_timing(caps, edid + d);

    const size_t blocks = length / 128u; /* whole 128-byte blocks (spec 12.1 step 1) */
    const size_t ext_count = edid[126];  /* extension count advertised in base byte 126 */
    size_t ext_max = ext_count < blocks - 1u ? ext_count : blocks - 1u;
    for (size_t i = 1; i <= ext_max; ++i) {
        const uint8_t *ext = edid + i * 128u;
        if (ext[0] != 0x02u) /* only CTA-861 extensions */
            continue;
        uint32_t ext_sum = 0u;
        for (size_t j = 0; j < 128u; ++j)
            ext_sum += ext[j];
        if ((ext_sum & 0xFFu) != 0u) /* CTA block checksum must be 0 */
            continue;
        const uint8_t dtd_off = ext[2]; /* DTD start offset D (spec 12.1 step 4) */
        if (dtd_off != 0u && (dtd_off < 4u || dtd_off > 127u))
            continue;       /* unusable DTD offset: skip this block */
        if (ext[3] & 0x40u) /* Basic Audio flag: 32/44.1/48 kHz LPCM */
            add_lpcm(caps, 0x09u, 0x07u, 0x01u);
        for (size_t d = dtd_off; d != 0u && d + 18u <= 127u; d += 18u)
            add_timing(caps, ext + d);
        size_t p = 4u; /* walk the Data Block Collection */
        while (p < dtd_off) {
            const uint8_t hdr = ext[p];
            ++p;
            const uint8_t type = static_cast<uint8_t>(hdr >> 5);
            const size_t len = hdr & 0x1Fu;
            if (len > dtd_off - p) break;         /* truncated block: stop walking */
            if (type == 1u && (len % 3u) == 0u) { /* Audio Data Block (spec 12.1 step 4) */
                for (size_t k = 0; k < len; k += 3u)
                    add_lpcm(caps, ext[p + k], ext[p + k + 1u], ext[p + k + 2u]);
            }
            if (type == 4u && len >= 3u) /* Speaker Allocation Data Block */
                caps.speakers = static_cast<uint8_t>(caps.speakers | ext[p] | (ext[p + 1u] & 0x08u));
            p += len;
        }
    }
    return caps;
}

/* Any format at any rate at all? */
inline constexpr uint32_t usable_rates(const lpcm_caps &caps, uint32_t unproven) noexcept {
    uint32_t mask = 0u;
    for (const pcm_format &f : kPcmFormats)
        mask |= format_rates(caps, f, unproven);
    return mask;
}

/* malum_hdmi_audio_test_sad=0xSSB0B1B2: one more descriptor, byte for byte as in an EDID, and the speakers SS
 * (first payload byte of the speaker block), for silent tests of formats the connected sink does not take. */
inline constexpr void add_test_descriptor(lpcm_caps &caps, uint32_t arg) noexcept {
    if (arg == 0u) return;
    add_lpcm(caps, static_cast<uint8_t>(arg >> 16), static_cast<uint8_t>(arg >> 8),
             static_cast<uint8_t>(arg));
    caps.speakers = static_cast<uint8_t>(caps.speakers | (arg >> 24));
}

/* ------------------------------------------------------------------ */
/* Section 13.5 / 13.9: from the float mix to the output samples.       */
/* ------------------------------------------------------------------ */

/* A mix sample as a signed fixed-point number with 31 fraction bits, computed on the bit pattern. Every
 * sample of up to 24 bits is exact. The range reaches to +/-32.0, so a mix above full scale is clipped after
 * the volume, and only when it still is above full scale then. NaN gives 0. */
inline constexpr int64_t kMixLimit = 1LL << 36;

inline constexpr int64_t mix_fixed(uint32_t u) noexcept {
    const uint32_t exp = (u >> 23) & 0xFFu;
    const int64_t sig = (u & 0x7FFFFFu) | 0x800000u;
    int64_t v = 0;
    if (exp == 255u && (u & 0x7FFFFFu) != 0u) return 0;
    if (exp >= 132u)
        v = kMixLimit;
    else if (exp >= 119u)
        v = sig << (exp - 119u);
    else if (exp > 95u)
        v = sig >> (119u - exp);
    return (u >> 31) ? -v : v;
}

/* Does the value lie between two steps of a `bits`-bit output? */
inline constexpr bool needs_rounding(int64_t v, uint32_t bits) noexcept {
    return (v & ((1LL << (32u - bits)) - 1)) != 0;
}

/* Volume, dither, rounding to the nearest step and the limit at full scale, in one go: rounding first and
 * scaling the result would lose the low bits twice. `gain` is Q0.16. `dither` is in units of 2^-32 steps. */
inline constexpr int32_t output_sample(int64_t v, uint32_t gain, uint32_t bits, int64_t dither) noexcept {
    const uint32_t shift = 48u - bits;
    const int64_t d = shift >= 32u ? dither * (1LL << (shift - 32u)) : dither >> (32u - shift);
    const int64_t p = v * static_cast<int64_t>(gain) + d, half = 1LL << (shift - 1u);
    const int64_t y = p >= 0 ? (p + half) >> shift : -((half - p) >> shift);
    const int64_t top = (1LL << (bits - 1u)) - 1;
    return static_cast<int32_t>(y > top ? top : y < -top - 1 ? -top - 1 : y);
}

/* Triangular dither, two steps wide from end to end: the difference of two uniform numbers. With it the
 * rounding error is noise of constant power that has nothing to do with the music; without it quiet passages
 * and everything played at a low volume are distorted. */
inline constexpr int64_t dither_next(uint64_t &state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return static_cast<int64_t>(state >> 32) - static_cast<int64_t>(state & 0xFFFFFFFFu);
}
inline constexpr uint64_t kDitherSeed = 0x9E3779B97F4A7C15ULL;

/* Dither only what has to be rounded. Samples that already fit the output pass unchanged at full volume, and
 * silence stays digital zero (some sinks mute their output on it). */
enum class mix_kind : uint8_t { silent, exact, rounded };

/* The mix buffer holds floats and is only ever read as their bit patterns. */
typedef uint32_t __attribute__((may_alias)) mix_word;

/* Gain for sample i of a ramp of `len` samples; volume steps and mute do not click. */
inline constexpr uint32_t ramp_gain(uint32_t from, uint32_t to, uint32_t i, uint32_t len) noexcept {
    if (from == to || i >= len) return to;
    return from < to ? from + (to - from) * i / len : from - (from - to) * i / len;
}

/* Convert `frames` frames of `channels` samples at `bits` (16 to 24), moving the gain from `from` to `to` over
 * `ramp` frames, and hand each to emit(i, samples). */
template <typename Emit>
inline mix_kind convert_mix(const mix_word *mix, uint32_t frames, uint32_t channels, uint32_t bits,
                            uint32_t from, uint32_t to, uint32_t ramp, uint64_t &rng, Emit emit) noexcept {
    bool silent = true;
    bool exact = from == 65536u && to == 65536u;
    if (from != 0u || to != 0u)
        for (uint32_t i = 0u; i < channels * frames; ++i) {
            const int64_t v = mix_fixed(mix[i]);
            silent = silent && v == 0;
            exact = exact && !needs_rounding(v, bits);
        }
    const mix_kind kind = silent ? mix_kind::silent : exact ? mix_kind::exact : mix_kind::rounded;
    const bool dither = kind == mix_kind::rounded && bits < 24u; /* a 24-bit step is below any DAC's noise */
    int32_t out[kMaxChannels] = {};
    for (uint32_t i = 0u; i < frames; ++i) {
        const uint32_t g = ramp_gain(from, to, i, ramp);
        for (uint32_t c = 0u; c < channels && !silent; ++c)
            out[c] = output_sample(mix_fixed(*mix++), g, bits, dither ? dither_next(rng) : 0);
        emit(i, out);
    }
    return kind;
}

/* The sample in a subframe word, as the low 24 bits. */
inline constexpr int32_t slot_of(uint32_t subframe) noexcept {
    return static_cast<int32_t>((subframe >> 4) & 0xFFFFFFu);
}

/* Running checksum of the samples sent, two channels at a time and without the silent pairs: a test program that knows what it played can
 * tell whether every sample arrived unchanged, once and in order. */
inline constexpr uint64_t kSentHashStart = 0xCBF29CE484222325ULL;

inline constexpr uint64_t sent_hash(uint64_t h, int32_t left_slot, int32_t right_slot) noexcept {
    const uint64_t w = (static_cast<uint64_t>(right_slot) & 0xFFFFFFu) << 24 |
                       (static_cast<uint64_t>(left_slot) & 0xFFFFFFu);
    return w == 0u ? h : (h ^ w) * 0x100000001B3ULL;
}

/* ------------------------------------------------------------------ */
/* Section 5.7 / 5.8: DMA40 control-block construction and validation.  */
/* ------------------------------------------------------------------ */

struct cb_geometry {
    uint64_t ring_phys;  /* sample ring physical base (spec 5.8) */
    uint64_t ring_bytes; /* sample ring size in bytes */
    uint64_t cb_phys;    /* 32-byte control block physical base */
    uint64_t fifo_phys;  /* HDMI_MAI_DATA FIFO physical address */
    uint32_t dreq;       /* peripheral DREQ line number */
    /* Revision-7 DMA40 transfer attributes decoded from the FDT dmas cell
     * (spec 5.8 / 9.5; see decode_dmas_cell below). The defaults match the
     * BCM2712 Pi DT cells (0x41FA000A / 0x41FA0011) except the multi-beat
     * burst, which the two spec 16.8 variants exercise explicitly. */
    bool wait_resp = true;    /* TI[2]: cell bit 27 clear -> wait for AXI write response */
    bool wide_source = false; /* SRCI[14:13]: cell bit 24 -> 128-bit source reads (SIZE_128) */
    bool wide_dest = false;   /* DESTI[14:13]: cell bit 25 -> 128-bit destination writes */
    bool burst = false;       /* SRCI/DESTI[11:8]: cell bit 30 -> 4-beat bursts (BURST_LENGTH = 3) */
};

struct cb_words {
    uint32_t ti;       /* transfer information (spec 5.8 word 0) */
    uint32_t src;      /* source address low (word 1) */
    uint32_t srci;     /* source address high & flags (word 2) */
    uint32_t dest;     /* destination address low (word 3) */
    uint32_t desti;    /* destination address high & flags (word 4) */
    uint32_t len;      /* total ring size in bytes (word 5) */
    uint32_t next_cb;  /* self-referencing cyclic link, cb_phys >> 5 (word 6) */
    uint32_t reserved; /* word 7 = 0 */
};

/* Validation invariants on CB construction (spec 5.8): non-zero addresses, alignment,
 * 40-bit limits, DREQ range, 4 GiB-boundary and overlap checks. */
inline constexpr bool cb_geometry_valid(const cb_geometry &g) noexcept {
    if (g.ring_phys == 0u || g.cb_phys == 0u || g.fifo_phys == 0u) return false;
    if ((g.fifo_phys & 3u) != 0u || g.fifo_phys >= (1ULL << 40)) return false;
    if (g.dreq == 0u || g.dreq > 31u) return false;
    if ((g.ring_phys & 15u) != 0u) /* 16-byte alignment for 128-bit source reads */
        return false;
    const uint64_t ring_end = g.ring_phys + g.ring_bytes;
    if (ring_end > 0x1000000000ULL) /* ring must stay below the 64 GiB DMA limit (spec 5.8) */
        return false;
    /* The ring must not cross a 4 GiB boundary: even the end-of-ring pointer has to stay in the
     * same 32-bit high-word window so SRCI readback cannot wrap at the boundary. */
    if ((ring_end >> 32) != (g.ring_phys >> 32)) return false;
    if ((g.cb_phys & 31u) != 0u || g.cb_phys + 32u > 0x1000000000ULL) return false;
    /* The 32-byte CB must not overlap the sample ring. */
    if (ring_end > g.cb_phys && g.cb_phys + 32u > g.ring_phys) return false;
    return true;
}

/* Build the eight 32-bit control-block words (spec 5.8). Returns false when the geometry is
 * invalid, in which case `out` is untouched. The transfer attributes (wait_resp, wide_source,
 * wide_dest, burst) are the spec 9.5 mappings of the FDT dmas cell flags: TI[2] = WAIT_RESP,
 * SRCI[14:13] = 2 (SIZE_128) for wide source reads, DESTI[14:13] = 2 for wide destination
 * writes, and BURST_LENGTH = 3 (4-beat bursts) in BOTH SRCI[11:8] and DESTI[11:8] when the
 * cell sets bit 30. */
inline constexpr bool build_cb(const cb_geometry &g, cb_words &out) noexcept {
    if (!cb_geometry_valid(g)) return false;
    out.ti = ((g.wait_resp ? (1u << 2) : 0u) | (g.dreq << 9) | (1u << 15));
    out.src = static_cast<uint32_t>(g.ring_phys & 0xFFFFFFFFULL);
    const uint32_t burst = g.burst ? (3u << 8) : 0u; /* 4-beat burst when cell bit 30 is set */
    out.srci = static_cast<uint32_t>(((g.ring_phys >> 32) & 0xFFu) | (1u << 12) |
                                     (g.wide_source ? (2u << 13) : 0u) | burst);
    out.dest = static_cast<uint32_t>(g.fifo_phys & 0xFFFFFFFFULL);
    out.desti =
        static_cast<uint32_t>(((g.fifo_phys >> 32) & 0xFFu) | (g.wide_dest ? (2u << 13) : 0u) | burst);
    out.len = static_cast<uint32_t>(g.ring_bytes);
    out.next_cb = static_cast<uint32_t>(g.cb_phys >> 5);
    out.reserved = 0u;
    return true;
}

/* Joining a running timeline: the cyclic block always starts at frame 0, so a stream that has to
 * continue at another frame starts with a one-shot block covering [frame, ring end) that links to the
 * cyclic block. The start is rounded up to 8 frames, whole 64-byte bursts for any even number of channels, which
 * keeps the 128-bit reads aligned. */
inline constexpr uint32_t kResumeAlignFrames = 8u;

inline constexpr uint32_t align_resume_frame(uint32_t frame, uint32_t ring_frames) noexcept {
    return ((frame + kResumeAlignFrames - 1u) / kResumeAlignFrames * kResumeAlignFrames) % ring_frames;
}

inline constexpr bool build_resume_cb(const cb_geometry &g, uint32_t frame, cb_words &out,
                                      uint32_t frame_bytes = 8u) noexcept {
    const uint64_t skip = static_cast<uint64_t>(frame) * frame_bytes;
    if ((frame % kResumeAlignFrames) != 0u || skip >= g.ring_bytes || !build_cb(g, out)) return false;
    /* the ring never crosses a 4 GiB boundary (cb_geometry_valid), so only the low word moves */
    out.src = static_cast<uint32_t>((g.ring_phys + skip) & 0xFFFFFFFFULL);
    out.len = static_cast<uint32_t>(g.ring_bytes - skip);
    return true;
}

/* ------------------------------------------------------------------ */
/* Section 4.2: firmware Device Tree DMA route discovery (pure given    */
/* the mapped FDT bytes; needs no KPI).                                 */
/* ------------------------------------------------------------------ */

struct dma_route {
    uint32_t dreq;     /* peripheral DREQ line number from the dmas specifier cell */
    uint32_t cs_flags; /* DT-cell bits mapping directly into DMA CS (spec 9.5: 0x30FF0000) */
    uint32_t dma_ph;   /* DMA40 controller phandle */
    bool wide_source;  /* cell bit 24: 128-bit source reads -> CB SRCI[14:13] = 2 */
    bool wide_dest;    /* cell bit 25: 128-bit destination writes -> CB DESTI[14:13] = 2 */
    bool no_wait_resp; /* cell bit 27: omit the AXI write-response wait -> CB TI[2] = 0 */
    bool burst;        /* cell bit 30: 4-beat bursts -> CB SRCI/DESTI[11:8] = 3 */
};

/* Decode one 32-bit DT `dmas` request specifier cell (spec 9.5). Bits [4:0] are the peripheral
 * DREQ line, bits [23:16] + [29:28] (QOS, PANIC_QOS, WAIT_FOR_WRITES, DISDEBUG) map directly
 * into DMA40 CS, and bits [24], [25], [27] and [30] are transfer-attribute flags that map into
 * the DMA40 control block (SRCI, DESTI, TI), never into CS. */
inline constexpr dma_route decode_dmas_cell(uint32_t cell) noexcept {
    return dma_route{
        /* dreq       */ cell & 0x1Fu,
        /* cs_flags   */ cell & 0x30FF0000u,
        /* dma_ph     */ 0u,
        /* wide_source*/ ((cell >> 24) & 1u) != 0u,
        /* wide_dest  */ ((cell >> 25) & 1u) != 0u,
        /* no_wait_resp*/ ((cell >> 27) & 1u) != 0u,
        /* burst      */ ((cell >> 30) & 1u) != 0u,
    };
}

/* DT node names per the Pi 5 firmware DTB (spec 4.1 note). */
inline constexpr const char *const kFdtDmaNode = "/axi/dma@10600";

inline constexpr const char *fdt_hdmi_node(uint32_t port) noexcept {
    switch (port) {
    case 0u:
        return "/soc@107c000000/hdmi@7c701400";
    case 1u:
        return "/soc@107c000000/hdmi@7c706400";
    default:
        return nullptr;
    }
}

inline constexpr const char *fdt_hdmi_compatible(uint32_t port) noexcept {
    switch (port) {
    case 0u:
        return "brcm,bcm2712-hdmi0";
    case 1u:
        return "brcm,bcm2712-hdmi1";
    default:
        return nullptr;
    }
}

/* True when the NUL-terminated FDT string property begins with `prefix` (spec 4.2 step 1:
 * "compatible begins with"). */
inline constexpr bool fdt_text_prefix(const firmware::FdtValue &v, const char *prefix) noexcept {
    if (!v.bytes) return false;
    size_t i = 0;
    while (prefix[i]) {
        if (i >= v.size || v.bytes[i] != static_cast<uint8_t>(prefix[i])) return false;
        ++i;
    }
    return i < v.size && v.bytes[i] == 0u; /* NUL-terminated */
}

/* Discover the DMA40 route for `port` from the firmware FDT (spec 4.2): verify the DMA40
 * controller node, the HDMI controller node and its `dmas` cell, channel-10 availability, and
 * extract the DREQ plus the DT-cell bits that map into CS. Fails (returns false) rather than
 * guessing a DREQ or claiming an unavailable channel. */
inline constexpr bool parse_dma_route(firmware::Tree tree, uint32_t port, dma_route &out) noexcept {
    const char *hdmi_path = fdt_hdmi_node(port);
    if (!hdmi_path) return false; /* port >= 2 (spec 16.8) */

    /* 1. DMA40 controller verification (spec 4.2 step 1). */
    const auto compat = tree.get(kFdtDmaNode, "compatible");
    if (!fdt_text_prefix(compat, "brcm,bcm2712-dma")) return false;
    const auto cells = tree.get(kFdtDmaNode, "#dma-cells");
    if (cells.size != 4u || firmware::load_be32(cells.bytes) != 1u) return false;
    const auto chan_mask = tree.get(kFdtDmaNode, "brcm,dma-channel-mask");
    if (chan_mask.size != 4u || !(firmware::load_be32(chan_mask.bytes) & (1u << 10)))
        return false; /* channel 10 must be available to the OS */
    const uint32_t dma_ph = tree.ph(kFdtDmaNode);
    if (dma_ph == 0u) return false;

    /* 2. HDMI controller and dmas cell discovery (spec 4.2 step 2). */
    const auto hdmi_compat = tree.get(hdmi_path, "compatible");
    if (!fdt_text_prefix(hdmi_compat, fdt_hdmi_compatible(port))) return false;
    const auto dmas = tree.get(hdmi_path, "dmas");
    if (dmas.size != 8u) return false; /* two big-endian 32-bit cells */
    const uint32_t dma_ref = firmware::load_be32(dmas.bytes);
    if (dma_ref != dma_ph) return false;
    const uint32_t cell = firmware::load_be32(dmas.bytes + 4u);
    const uint32_t dreq = cell & 0x1Fu; /* bits [4:0]: peripheral DREQ line number (spec 9.5) */
    if (dreq == 0u || dreq > 31u) return false;

    /* Spec 9.5: only QOS/PANIC_QOS ([23:16]) and WAIT_FOR_WRITES/DISDEBUG ([29:28]) map into
     * CS; bits [24], [25], [27] and [30] are control-block transfer attributes. */
    out.dreq = dreq;
    out.cs_flags = cell & 0x30FF0000u;
    out.wide_source = ((cell >> 24) & 1u) != 0u;
    out.wide_dest = ((cell >> 25) & 1u) != 0u;
    out.no_wait_resp = ((cell >> 27) & 1u) != 0u;
    out.burst = ((cell >> 30) & 1u) != 0u;
    out.dma_ph = dma_ph;
    return true;
}

/* Ported from Pectin (github.com/Cosmo/pectin, e10faa11 / 0871757e) by FynnHicken / Cosmo;
 * MIT license.
 * BCM2712 D0 silicon (HVS version 0x54) remaps HDMI0/HDMI1 MAI DREQs from C0's 10/17 to
 * 12/13. The bootloader normally supplies the D0 values with overlays/bcm2712d0.dtbo. This
 * covers a boot volume without that overlay. */
inline constexpr uint32_t resolve_dreq(uint32_t port, uint32_t hvs_version, uint32_t fdt_dreq) noexcept {
    if (hvs_version == 0x54u) {
        if (port == 0u && fdt_dreq == 10u) return 12u;
        if (port == 1u && fdt_dreq == 17u) return 13u;
    }
    return fdt_dreq;
}

/* ------------------------------------------------------------------ */
/* Section 13.4 step 4: watchdog loop tracking (revision 5 rule).       */
/* ------------------------------------------------------------------ */

/* Modular forward distance from the last accepted position `last` (L) to the read
 * position `now` (k): d = (k - L + N) mod N. The unsigned 32-bit wraparound makes the
 * intermediate k - L + N exact for L, k < N: when k < L the wraparound yields
 * N + k - L directly; when k >= L the value is k - L + N, whose reduction mod N is
 * k - L. `ring` must be non-zero. */
inline constexpr uint32_t forward_distance(uint32_t last, uint32_t now, uint32_t ring) noexcept {
    return (now - last + ring) % ring;
}

/* Expected frame advance for a nanosecond interval at `fs_hz` (spec 13.4 step 4):
 * E = floor(dt_ns * fs / 10^9). dt_ns * fs overflows 64 bits for long intervals
 * (e.g. 10^15 ns at 192 kHz), so dt_ns is split into whole seconds S and the
 * sub-second remainder R: E = S * fs + floor(R * fs / 10^9). Both products fit
 * 64 bits for any realistic stream uptime. */
inline constexpr uint64_t expected_frames(uint64_t dt_ns, uint32_t fs_hz) noexcept {
    const uint64_t whole_s = dt_ns / 1000000000ULL;
    const uint64_t rem_ns = dt_ns % 1000000000ULL;
    return whole_s * fs_hz + (rem_ns * fs_hz) / 1000000000ULL;
}

/* Back-calculate the nanoseconds equivalent of `frames` frames at `fs_hz`:
 * floor(frames * 10^9 / fs), overflow-safe by splitting frames into whole seconds'
 * worth of frames and the sub-second remainder (spec 13.4 loop-timestamp clamping
 * rule: the wrap timestamp is t_now minus this many nanoseconds). */
inline constexpr uint64_t frames_to_nanoseconds(uint64_t frames, uint32_t fs_hz) noexcept {
    const uint64_t whole_s = frames / fs_hz; /* whole seconds' worth of frames */
    const uint64_t rem_f = frames % fs_hz;   /* sub-second remainder */
    return whole_s * 1000000000ULL + (rem_f * 1000000000ULL) / fs_hz;
}

/* Normal-tick classification (spec 13.4 step 4, E < N/2): d = 0 is no progress;
 * 0 < d < N/2 is genuine forward progress (a ring wrap occurred iff k < L);
 * d >= N/2 is an apparent backward step — noise or a read racing a control-block
 * reload — that is neither a wrap nor progress. */
enum class normal_tick_class : uint8_t { no_progress, progress, wrap, reject };

inline constexpr normal_tick_class classify_normal_tick(uint32_t last, uint32_t k, uint32_t ring) noexcept {
    const uint32_t d = forward_distance(last, k, ring);
    if (d == 0u) return normal_tick_class::no_progress;
    if (d < (ring >> 1)) return (k < last) ? normal_tick_class::wrap : normal_tick_class::progress;
    return normal_tick_class::reject;
}

/* Late-tick resolution (spec 13.4 step 4, E >= N/2): the non-negative number of extra
 * complete ring revolutions q that brings the unwrapped candidate advance q*N + d
 * closest to E. If E <= d then q = 0, else q = floor((E - d + N/2) / N). */
inline constexpr uint64_t late_tick_revolutions(uint64_t E, uint32_t d, uint32_t ring) noexcept {
    return (E <= d) ? 0u : (E - d + (ring >> 1)) / ring;
}

/* Late-tick consistency cross-check: accept the reading only when
 * |q*N + d - E| <= N/4 (a quarter ring period — wide enough to absorb clock
 * tolerance, work-loop jitter and DMA burst quantization, narrow enough to reject
 * backward-glitch reads and grossly mismatched rates). */
inline constexpr bool late_tick_accept(uint64_t a_adv, uint64_t E, uint32_t ring) noexcept {
    const uint64_t tol = ring >> 2;
    return (a_adv >= E) ? ((a_adv - E) <= tol) : ((E - a_adv) <= tol);
}

/* Loop timestamp clamping (spec 13.4 clamping rule — strictly increasing, never in
 * the future): CoreAudio HAL's HALS_IORawClock treats any non-increasing or future
 * loop timestamp as a broken IO timeline and blocks playback indefinitely. If
 * t_now <= t_prev use t_now; otherwise
 * t_wrap = min(t_now, max(t_raw, t_prev + 1)). */
inline constexpr uint64_t clamp_wrap_timestamp(uint64_t t_prev, uint64_t t_now, uint64_t t_raw) noexcept {
    if (t_now <= t_prev) return t_now;
    const uint64_t floor_ts = t_prev + 1u;
    const uint64_t raised = (t_raw > floor_ts) ? t_raw : floor_ts;
    return (t_now < raised) ? t_now : raised;
}

/* Current-frame selection (spec 13.3 kSlotAudioCurrentFrame): return the live DMA40
 * position k only when it is a small forward advance within the same loop
 * (d < N/2 AND k >= L, meaning k neither stepped backward nor wrapped past frame 0
 * ahead of the watchdog's loop-count increment); otherwise return the published
 * last accepted position L. `live` is false when the stream is inactive or the live
 * position is unreadable. Pure read-only selection: never writes L, never calls
 * takeTimeStamp, never touches watchdog state. */
inline constexpr uint32_t select_current_frame(uint32_t last, uint32_t k, bool live, uint32_t ring) noexcept {
    if (!live) return last;
    const uint32_t d = forward_distance(last, k, ring);
    return (d < (ring >> 1) && k >= last) ? k : last;
}

/* ------------------------------------------------------------------ */
/* Round 9: the software clock that stands in for the DMA position      */
/* while the link is down, and the policies around it.                  */
/* ------------------------------------------------------------------ */

/* Ring position `dt_ns` after the anchor position, at the nominal rate. */
inline constexpr uint32_t soft_frame(uint32_t anchor, uint64_t dt_ns, uint32_t fs_hz,
                                     uint32_t ring) noexcept {
    return static_cast<uint32_t>((anchor + expected_frames(dt_ns, fs_hz)) % ring);
}

/* Wait before the next attempt to bring the HDMI transport back while the sink state has not changed:
 * 1 s, 5 s, 30 s, then 0 = give up until the sink changes or the engine restarts. */
inline constexpr uint32_t retry_delay_ms(uint32_t attempts) noexcept {
    return attempts == 0u ? 1000u : attempts == 1u ? 5000u : attempts == 2u ? 30000u : 0u;
}

/* How long bringing the transport up may take. It runs on the work loop that hands out loop timestamps, so
 * the whole attempt with everything it has to undo stays within kStartLimitMs (spec 13.4). Both InfoFrame
 * handshakes together get until kStartForwardMs after the beginning; an undo gets until kStartUndoMs. In
 * between lie the busy waits for the DMA channel. A stop has kStopUndoMs for its handshake. */
inline constexpr uint32_t kStartLimitMs = 250u;
inline constexpr uint32_t kStartForwardMs = 120u;
inline constexpr uint32_t kStartUndoMs = 210u;
inline constexpr uint32_t kStopUndoMs = 90u;
inline constexpr uint32_t kDmaPollUs = 50u;
inline constexpr uint32_t kDmaStartPolls = 200u; /* until ACTIVE */
inline constexpr uint32_t kDmaDrainPolls = 200u; /* until the bus transactions are done */
inline constexpr uint32_t kDmaIdlePolls = 200u;  /* until the reset has cleared CB */

/* The longest attempt: the DMA fails at the last moment and the undo handshake never ends. `extra_ms` is
 * what oversleeping and log lines add after the last deadline. */
inline constexpr uint32_t worst_start_ms(uint32_t extra_ms) noexcept {
    const uint32_t dma = (kDmaStartPolls + kDmaDrainPolls + kDmaIdlePolls) * kDmaPollUs / 1000u;
    const uint32_t before_undo = kStartForwardMs + dma;
    return (before_undo > kStartUndoMs ? before_undo : kStartUndoMs) + extra_ms;
}
static_assert(worst_start_ms(40u) <= kStartLimitMs);

/* Sink state word (spec 12.3): bit 0 READY, bit 1 INVALIDATED, [31:2] generation. */
inline constexpr bool sink_word_ready(uint32_t word) noexcept {
    return (word & 3u) == 1u;
}
inline constexpr uint32_t sink_word_next_ready(uint32_t word) noexcept {
    return (((word >> 2) + 1u) << 2) | 1u;
}

/* Which connector plays: the preferred one when its sink takes audio, else the other, else none. */
inline constexpr uint32_t kNoPort = 2u;

inline constexpr uint32_t pick_port(uint32_t preferred, uint32_t word0, uint32_t word1) noexcept {
    const bool ready[2] = {sink_word_ready(word0), sink_word_ready(word1)};
    if (preferred < 2u && ready[preferred]) return preferred;
    return ready[0] ? 0u : ready[1] ? 1u : kNoPort;
}

/* Distance from the live DMA position to the first frame a clip call writes. Three quarters of a ring or more means
 * the DMA had already passed the start of the range: those frames were played before they were written. Half a ring
 * is not enough: Safari writes 4096 frames at a time, and what is left of them at the end of the ring comes as a
 * second call, up to 4096 + 512 + 4095 frames ahead. */
inline constexpr bool clip_is_late(uint32_t dma_frame, uint32_t first, uint32_t ring) noexcept {
    return forward_distance(dma_frame, first, ring) >= ring - (ring >> 2);
}

/* Statistics on how far ahead of the DMA the client's samples are written, to tell a late first write of a
 * stream from a margin that is too thin in steady playback. One writer (the clip path); the work loop only
 * reads single words. */
inline constexpr uint32_t kLeadBins = 8u;
inline constexpr uint32_t kLeadBinFloor[kLeadBins] = {0u, 64u, 128u, 256u, 512u, 768u, 1024u, 2048u};
inline constexpr uint32_t kClipPauseMs = 200u;   /* no write for this long: the next one begins anew */
inline constexpr uint32_t kClipSettleMs = 1000u; /* late writes after this much writing count as steady */

struct clip_stats {
    uint32_t calls;
    uint32_t late;          /* the DMA had already passed the first frame of the range */
    uint32_t late_steady;   /* those more than kClipSettleMs after writing began */
    uint32_t max_late_by;   /* frames */
    uint32_t min_lead;      /* smallest lead of a write that was in time */
    uint32_t first_clip_ms; /* times since the start of the stream */
    uint32_t first_late_ms;
    uint32_t last_late_ms;
    uint32_t first_late_call; /* 1 = the very first write; 0 = none was late */
    uint32_t began_ms;
    uint32_t last_ms;
    uint32_t bins[kLeadBins]; /* writes in time, by lead: bins[i] from kLeadBinFloor[i] up */
};

inline void clip_note(clip_stats &s, uint32_t now_ms, uint32_t dma_frame, uint32_t first,
                      uint32_t ring) noexcept {
    const auto set = [](uint32_t &field, uint32_t v) { __atomic_store_n(&field, v, __ATOMIC_RELAXED); };
    if (s.calls == 0u) {
        set(s.first_clip_ms, now_ms);
        set(s.min_lead, ring);
    }
    if (s.calls == 0u || now_ms - s.last_ms > kClipPauseMs) set(s.began_ms, now_ms);
    set(s.last_ms, now_ms);
    set(s.calls, s.calls + 1u);
    const uint32_t lead = forward_distance(dma_frame, first, ring);
    if (clip_is_late(dma_frame, first, ring)) {
        if (s.late == 0u) {
            set(s.first_late_ms, now_ms);
            set(s.first_late_call, s.calls);
        }
        set(s.last_late_ms, now_ms);
        set(s.late, s.late + 1u);
        if (now_ms - s.began_ms > kClipSettleMs) set(s.late_steady, s.late_steady + 1u);
        if (ring - lead > s.max_late_by) set(s.max_late_by, ring - lead);
        return;
    }
    if (lead < s.min_lead) set(s.min_lead, lead);
    uint32_t bin = 0u;
    while (bin + 1u < kLeadBins && lead >= kLeadBinFloor[bin + 1u])
        ++bin;
    set(s.bins[bin], s.bins[bin] + 1u);
}

/* The playback offset in frames: the boot argument when it is sane, else the default. */
inline constexpr uint32_t pick_offset(uint32_t wanted, uint32_t fallback, uint32_t ring) noexcept {
    return wanted >= 64u && wanted <= ring / 4u ? wanted : fallback;
}

/* The default offset covers scheduling delays, which are a time and not a number of frames. */
inline constexpr uint32_t offset_for_rate(uint32_t base, uint32_t hz) noexcept {
    return hz > 96000u ? 4u * base : hz > 48000u ? 2u * base : base;
}

/* FNV-1a over the EDID: tells "the same monitor came back" from "another one". */
inline constexpr uint64_t edid_hash(const uint8_t *edid, size_t length) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    for (size_t i = 0u; edid && i < length; ++i)
        h = (h ^ edid[i]) * 0x100000001B3ULL;
    return h;
}

/* Product name from the EDID display descriptors (tag 0xFC): up to 13 characters, ended by a line feed.
 * `out` always ends up NUL-terminated; false when there is no usable name. */
inline constexpr bool edid_monitor_name(const uint8_t *edid, size_t length, char *out,
                                        size_t out_size) noexcept {
    if (!out || out_size == 0u) return false;
    out[0] = '\0';
    if (!edid || length < 128u) return false;
    for (size_t d = 54u; d + 18u <= 126u; d += 18u) {
        if (edid[d] != 0u || edid[d + 1u] != 0u || edid[d + 3u] != 0xFCu) continue;
        size_t n = 0u;
        for (size_t i = 5u; i < 18u && n + 1u < out_size; ++i) {
            const uint8_t ch = edid[d + i];
            if (ch < 0x20u || ch > 0x7Eu) break;
            out[n++] = static_cast<char>(ch);
        }
        while (n > 0u && out[n - 1u] == ' ')
            --n;
        out[n] = '\0';
        return n > 0u;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Section 14 item 12: measured ring consumption rate.                  */
/* ------------------------------------------------------------------ */

/* 128-bit / 64-bit unsigned division by 128 shift-subtract steps: the freestanding
 * kernel has no __udivti3 (64-bit multiply/divide link fine). `n_hi:n_lo` is the
 * 128-bit numerator, `d` the divisor — must be non-zero and < 2^63 so the
 * shift-subtract remainder cannot overflow 64 bits. Returns the quotient (which
 * must fit 64 bits; only a diagnostic consumes it); the remainder is stored
 * through `rem` when non-null. */
inline constexpr uint64_t div_u128_by_u64(uint64_t n_hi, uint64_t n_lo, uint64_t d, uint64_t *rem) noexcept {
    uint64_t quo = 0u;
    uint64_t r = 0u;
    for (int i = 127; i >= 0; --i) {
        const uint64_t bit = (i >= 64) ? ((n_hi >> (i - 64)) & 1u) : ((n_lo >> i) & 1u);
        r = (r << 1) | bit;
        if (r >= d) {
            r -= d;
            quo |= (1ULL << i);
        }
    }
    if (rem) *rem = r;
    return quo;
}

/* Measured ring consumption rate in frames per second (spec 14 item 12):
 * floor((U * 10^9 + floor(dt_ns / 2)) / dt_ns), or 0 when dt_ns = 0. The
 * U * 10^9 product overflows 64 bits for streams older than ~4.4 days at 48 kHz
 * (spec 16.9 row 6 exercises it), so the numerator is formed in 128 bits and
 * divided with the shift-subtract helper. */
inline constexpr uint64_t consumption_rate(uint64_t frames, uint64_t dt_ns) noexcept {
    if (dt_ns == 0u) return 0u;
    const __uint128_t num =
        static_cast<__uint128_t>(frames) * 1000000000ULL + static_cast<__uint128_t>(dt_ns >> 1);
    return div_u128_by_u64(static_cast<uint64_t>(num >> 64), static_cast<uint64_t>(num), dt_ns, nullptr);
}

/* ------------------------------------------------------------------ */
/* Section 13.9: software volume and mute.                               */
/* ------------------------------------------------------------------ */

/* Octave-base table for the Q0.16 gain mapping (spec 13.9): B[r] =
 * round(65536 * 2^(-r/16)) for r in {0..15} (16 semitone steps per octave,
 * 1.5 dB per step; 11 octaves span the full -66.2266 dB .. 0 dB range). */
inline constexpr uint32_t kOctaveBases[16] = {65536u, 62757u, 60097u, 57549u, 55109u, 52773u, 50535u, 48393u,
                                              46341u, 44376u, 42495u, 40693u, 38968u, 37316u, 35734u, 34219u};

/* Q0.16 gain for volume step v in [0, 176] (spec 13.9): v = 0 gives 0 (silent bottom
 * step), v = 176 gives 65536 (exact unity). For 1 <= v <= 176: a = 176 - v,
 * q = a / 16, r = a mod 16, and g = B[r] right-shifted by q with round-half-up.
 * Values outside [0, 176] return 0. Strictly monotonically increasing over the
 * whole range (spec 16.10). */
inline constexpr uint32_t volume_gain(uint32_t v) noexcept {
    if (v == 0u || v > 176u) return 0u;
    const uint32_t a = 176u - v; /* 0..175 */
    const uint32_t q = a >> 4;   /* 0..10 */
    const uint32_t r = a & 15u;
    const uint32_t b = kOctaveBases[r];
    if (q == 0u) return b;
    return (b + (1u << (q - 1))) >> q; /* round-half-up */
}

/* Volume step before the user has chosen one: -9.03 dB, three quarters of the slider. A TV has its own volume
 * control, so this can be close to full scale without the first sound being a shock. */
inline constexpr uint32_t kStartVolume = 152u;

/* ------------------------------------------------------------------ */
/* Section 7.1 / 7.2: MAI FIFO threshold tuple, validation and the       */
/* stepping-specific packing of HDMI_MAI_THR.                            */
/* ------------------------------------------------------------------ */

struct thr_fields {
    uint32_t panic_low;  /* FIFO fill level at/below which MAI asserts panic (entries) */
    uint32_t panic_high; /* FIFO fill level at/above which panic deasserts (entries) */
    uint32_t dreq_low;   /* FIFO fill level at/below which MAI asserts normal DREQ */
    uint32_t dreq_high;  /* FIFO fill level at/above which normal DREQ deasserts */
};

/* Default threshold tuple, derived from first principles (spec 7.2 constraint 4; full
 * justification in NOTES.md "Round-8 fixes"):
 * - PANICLOW = 8: at 192 kHz the MAI drains 384,000 subframes/s (2.6 us per subframe), so
 *   8 entries hold ~21 us of panic buffer — enough to cover worst-case AXI/memory latency
 *   without underflowing (ERRORE) while staying well clear of 0.
 * - PANICHIGH = 16 (~42 us of lead): panic deasserts a full 8 entries above the assert
 *   level, giving hysteresis that survives one full drain-to-refill cycle.
 * - DREQLOW = 24: normal DREQ refills the FIFO before it drains to the panic watermark,
 *   leaving 16 entries (8 frames) of normal-operating slack.
 * - DREQHIGH = 28 = 32 - B with B = 4: the Pi DT dmas cell sets the multi-beat burst flag
 *   (spec 9.5 bit 30), so each destination burst writes 4 FIFO entries; ending the DREQ
 *   hysteresis at 32 - B guarantees an in-flight 4-word burst can always complete below
 *   the 32-entry physical FIFO ceiling. DREQHIGH = 48 (the old round-7 default) can never
 *   be reached, so DREQ stays asserted forever and the unpaced DMA overruns the FIFO.
 * All four fields satisfy 1 <= PANICLOW <= PANICHIGH <= DREQLOW <= DREQHIGH <= 32 - B. */
inline constexpr thr_fields thr_default() noexcept {
    return {8u, 16u, 24u, 28u};
}

/* Validate a threshold tuple (spec 7.2 hard constraints 1-3): the chain
 * 1 <= PANICLOW <= PANICHIGH <= DREQLOW <= DREQHIGH <= 32 - B implies both the ordering /
 * hysteresis constraints (PANICLOW <= PANICHIGH, DREQLOW <= DREQHIGH, PANIC* <= DREQ*) and
 * the non-zero panic margin. `burst_words` is the destination burst length B in {1, 4}
 * words. Any tuple with DREQHIGH >= 32 (e.g. the old DREQHIGH = 48) is rejected. */
inline constexpr bool thr_valid(const thr_fields &t, uint32_t burst_words) noexcept {
    if (burst_words != 1u && burst_words != 4u) return false;
    const uint32_t ceiling = 32u - burst_words; /* 31 for B = 1, 28 for B = 4 */
    return t.panic_low >= 1u && t.panic_low <= t.panic_high && t.panic_high <= t.dreq_low &&
           t.dreq_low <= t.dreq_high && t.dreq_high <= ceiling;
}

/* Pack a threshold tuple into the stepping-specific HDMI_MAI_THR layout (spec 7.1):
 * C0 (hvs 0x53) uses 6-bit fields at shifts 0/8/16/24; D0 (hvs 0x54) uses 7-bit fields at
 * shifts 0/7/15/23. Field order is DREQLOW | DREQHIGH | PANICLOW | PANICHIGH. */
inline constexpr uint32_t thr_pack(const thr_fields &t, bool d0) noexcept {
    if (d0) return (t.panic_high << 23) | (t.panic_low << 15) | (t.dreq_high << 7) | t.dreq_low;
    return (t.panic_high << 24) | (t.panic_low << 16) | (t.dreq_high << 8) | t.dreq_low;
}

/* Unpack an HDMI_MAI_THR word with the stepping-specific layout (exact inverse of
 * thr_pack: the aggregate initializer follows the thr_fields member order
 * {panic_low, panic_high, dreq_low, dreq_high}, so the DREQ fields come last here). */
inline constexpr thr_fields thr_unpack(uint32_t word, bool d0) noexcept {
    if (d0) return {(word >> 15) & 0x7Fu, (word >> 23) & 0x7Fu, word & 0x7Fu, (word >> 7) & 0x7Fu};
    return {(word >> 16) & 0x3Fu, (word >> 24) & 0x3Fu, word & 0x3Fu, (word >> 8) & 0x3Fu};
}

/* ------------------------------------------------------------------ */
/* Section 13.4 step 4: raw-motion tracking, stall vs position-source    */
/* classification, and the non-aliasing raw-rate probe.                  */
/* ------------------------------------------------------------------ */

/* Raw-motion detection (spec 13.4 step 4): a readable tick shows raw DMA motion when its
 * (A, L_rem) tuple differs from the previous tick's snapshot. On the first readable tick
 * of a stream there is no snapshot yet, so motion is (A != P_ring || L_rem != B_ring) —
 * a channel parked at the ring head with the full remaining count has not moved. */
inline constexpr bool raw_moved(uint64_t a, uint32_t len, bool first, uint64_t a_prev, uint32_t len_prev,
                                uint64_t ring_phys, uint32_t ring_bytes) noexcept {
    if (first) return a != ring_phys || len != ring_bytes;
    return a != a_prev || len != len_prev;
}

/* Position-source fault trigger 1 (spec 13.4): the consecutive-rejected-reading counter
 * reaches its configurable threshold (default 5 — a transient CB-reload race or bus-read
 * glitch produces at most 1-2 rejected ticks; 5 consecutive rejections (~50 ms at the
 * 10 ms poll period) eliminates single-glitch false positives). */
inline constexpr bool reject_count_fault(uint32_t consecutive_rejects, uint32_t threshold) noexcept {
    return consecutive_rejects >= threshold;
}

/* Single-wrap forward byte advance between two raw 40-bit source addresses inside the
 * ring (spec 10.4 probe): dB = (A_i - A_{i-1} + B_ring) mod B_ring. Unsigned wraparound
 * makes the expression exact for both orderings (A_i < A_{i-1} yields B_ring - d). */
inline constexpr uint64_t probe_delta_bytes(uint64_t a_prev, uint64_t a_now, uint32_t ring_bytes) noexcept {
    return (a_now - a_prev + ring_bytes) % ring_bytes;
}

/* Non-aliasing raw-rate probe rate (spec 10.4): R_raw = 0 when dt_ns = 0, else
 * floor((floor(dB / 8) * 10^9 + floor(dt_ns / 2)) / dt_ns) — the same rounded-to-nearest
 * 64/128-bit division shape as consumption_rate, with the frame count floor(dB / 8). */
inline constexpr uint64_t raw_rate_frames_per_s(uint64_t delta_b, uint64_t dt_ns,
                                                uint32_t frame_bytes = 8u) noexcept {
    return consumption_rate(delta_b / frame_bytes, dt_ns);
}

/* Burst-derived probe byte floor (spec 10.4): B_burst = (1 + BURST_LENGTH) x B_beat is
 * the byte advance of a single DMA40 source burst. BURST_LENGTH is the CB field value
 * (3 = 4-beat burst when the FDT dmas cell sets bit 30, 0 = 1-beat otherwise) and
 * B_beat is the source read width in bytes (16 with SIZE_128 / SRCI[14:13] = 2, else 4).
 * The probe requires the wrapped byte advance to STRICTLY exceed 2 x B_burst — 128
 * bytes in the Pi DT configuration (BURST_LENGTH = 3 + SIZE_128), 32 bytes when
 * BURST_LENGTH = 0 with SIZE_128 — replacing the obsolete flat 64-byte floor. */
inline constexpr uint64_t probe_floor_bytes(uint32_t burst_length, uint32_t beat_bytes) noexcept {
    return 2ULL * (static_cast<uint64_t>(burst_length) + 1ULL) * static_cast<uint64_t>(beat_bytes);
}

/* Position-source fault trigger 2 (spec 13.4 / 10.4): the deliberate-delay probe
 * measures a valid measurement (dt_ns > 0) whose wrapped byte advance STRICTLY
 * exceeds the burst-derived floor min_bytes = 2 x B_burst (probe_floor_bytes; 128
 * bytes with BURST_LENGTH = 3 and SIZE_128) AND whose implied frame rate
 * R_raw > factor * fs (default factor 4: normal consumption tracks fs within a few
 * hundred ppm, unpaced DMA40 runs at 20x-1000x fs). */
inline constexpr bool probe_runaway(uint64_t delta_b, uint64_t dt_ns, uint32_t fs_hz, uint64_t min_bytes,
                                    uint32_t rate_factor, uint32_t frame_bytes = 8u) noexcept {
    if (delta_b <= min_bytes || dt_ns == 0u) return false;
    return raw_rate_frames_per_s(delta_b, dt_ns, frame_bytes) > static_cast<uint64_t>(rate_factor) * fs_hz;
}

} // namespace malum::hdmi_audio::calc