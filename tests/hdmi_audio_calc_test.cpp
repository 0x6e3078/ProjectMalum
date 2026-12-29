// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* Host unit tests for src/hdmi_audio_calc.hpp: every test vector of spec section 16.
 * Plain C++20 with main(); only <cstdio>, <cstdint> and <cstring>. */

#include <stdint.h>

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

#include "hdmi_audio_calc.hpp"

/* The test bodies below sit in an anonymous namespace at global scope, while the
 * headers nest their names one or two levels deep (malum::hdmi_audio::calc,
 * malum::firmware). File-scope aliases make the unqualified `calc::` /
 * `firmware::` references inside resolve without re-indenting the whole file. */
namespace calc = malum::hdmi_audio::calc;
namespace firmware = malum::firmware;

namespace {

int g_checks = 0;
int g_failures = 0;

void u64_hex(uint64_t v, char *out) {
    static const char digits[] = "0123456789abcdef";
    char tmp[17];
    int n = 0;
    do {
        tmp[n++] = digits[v & 15u];
        v >>= 4;
    } while (v);
    out[0] = '0';
    out[1] = 'x';
    for (int i = 0; i < n; ++i)
        out[2 + i] = tmp[n - 1 - i];
    out[2 + n] = '\0';
}

void report(const char *name, uint64_t expected, uint64_t actual) {
    ++g_checks;
    if (expected != actual) {
        ++g_failures;
        char e[24], a[24];
        u64_hex(expected, e);
        u64_hex(actual, a);
        std::printf("FAIL %s: expected %s, actual %s\n", name, e, a);
    }
}

void report_bool(const char *name, bool expected, bool actual) {
    report(name, expected ? 1u : 0u, actual ? 1u : 0u);
}

void report_ptr(const char *name, const void *expected, const void *actual) {
    ++g_checks;
    if (expected != actual) {
        ++g_failures;
        std::printf("FAIL %s: expected %p, actual %p\n", name, expected, actual);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.1: rate table and MAI divider vectors.                       */
/* ------------------------------------------------------------------ */

void test_rate_table() {
    struct expected_row {
        uint32_t hz;
        uint8_t cta_bit;
        uint8_t mai;
        uint8_t iec;
        uint32_t n;
        uint32_t smp;
    };
    const expected_row rows[7] = {
        {32000u, 0u, 7u, 0x3u, 4096u, 0x000D2F00u},    {44100u, 1u, 8u, 0x0u, 6272u, 0x01D4C030u},
        {48000u, 2u, 9u, 0x2u, 6144u, 0x0008CA00u},    {88200u, 3u, 11u, 0x8u, 12544u, 0x00EA6030u},
        {96000u, 4u, 12u, 0xAu, 12288u, 0x00046500u},  {176400u, 5u, 14u, 0xCu, 25088u, 0x00753030u},
        {192000u, 6u, 15u, 0xEu, 24576u, 0x00046501u},
    };
    char name[64];
    for (size_t i = 0; i < 7u; ++i) {
        const expected_row &er = rows[i];
        std::snprintf(name, sizeof(name), "16.1 rate table hz=%u", er.hz);
        const calc::rate_info *ri = calc::find_rate(er.hz);
        report_bool(name, ri != nullptr, true); /* non-null presence */
        if (!ri) continue;
        std::snprintf(name, sizeof(name), "16.1 cta_bit %u Hz", er.hz);
        report(name, er.cta_bit, ri->cta_bit);
        std::snprintf(name, sizeof(name), "16.1 mai_rate_code %u Hz", er.hz);
        report(name, er.mai, ri->mai_rate_code);
        std::snprintf(name, sizeof(name), "16.1 iec_fs_code %u Hz", er.hz);
        report(name, er.iec, ri->iec_fs_code);
        std::snprintf(name, sizeof(name), "16.1 hdmi_n %u Hz", er.hz);
        report(name, er.n, ri->hdmi_n);
        std::snprintf(name, sizeof(name), "16.1 table smp %u Hz", er.hz);
        report(name, er.smp, ri->smp_value);
        std::snprintf(name, sizeof(name), "16.1 formula smp %u Hz", er.hz);
        report(name, er.smp, calc::smp_register_value(er.hz));
    }
    /* Unknown rates have no row and no formula value. */
    report_ptr("16.1 find_rate(48001)", nullptr, calc::find_rate(48001u));
    report("16.1 smp_register_value(48001)", 0u, calc::smp_register_value(48001u));

    /* Default selection from bitmask (spec 12.1 step 5). */
    report("16.1 preferred_rate(0x7F) == 48000", 48000u, calc::preferred_rate(0x7Fu));
    const uint32_t pick_03 = calc::preferred_rate(0x03u);
    report_bool("16.1 preferred_rate(0x03) in {32000,44100}", pick_03 == 32000u || pick_03 == 44100u, true);
    report("16.1 preferred_rate(0x01) == 32000", 32000u, calc::preferred_rate(0x01u));
    report("16.1 preferred_rate(0x00) == 0", 0u, calc::preferred_rate(0x00u));
    report("16.1 rate_in_mask(0x04, 48000)", 1u, calc::rate_in_mask(0x04u, 48000u) ? 1u : 0u);
    report("16.1 rate_in_mask(0x04, 96000)", 0u, calc::rate_in_mask(0x04u, 96000u) ? 1u : 0u);
}

/* ------------------------------------------------------------------ */
/* Spec 4.1 / 5.2: MAI register window addressing and the HDMI_MAI_FMT */
/* word (the two pure parts the round-6 hardware fix depends on).      */
/* ------------------------------------------------------------------ */

void test_mai_window() {
    char name[80];
    /* Spec 4.1: the shared HD / MAI block base, the per-port window offsets and the
     * 0x14-byte window size. */
    constexpr uint64_t kBase = 0x107C720000ULL;
    const uint64_t windows[2] = {0x10ULL, 0x30ULL};
    /* Spec 5.2: the five HDMI_MAI_* register offsets, all relative to the port window. */
    const uint32_t regs[5] = {0x00u, 0x04u, 0x08u, 0x0Cu, 0x10u}; /* CTL, THR, FMT, DATA, SMP */

    for (uint32_t port = 0; port < 2u; ++port) {
        const uint64_t window_base = kBase + windows[port];
        for (size_t r = 0; r < 5u; ++r) {
            const uint64_t addr = calc::mai_reg_addr(port, regs[r]);
            std::snprintf(name, sizeof(name), "4.1/5.2 port %u reg 0x%02x address", port, regs[r]);
            report(name, window_base + regs[r], addr);
            std::snprintf(name, sizeof(name), "4.1/5.2 port %u reg 0x%02x in window", port, regs[r]);
            report_bool(name, addr >= window_base && addr + 4u <= window_base + calc::kMaiWindowSize, true);
        }
        /* Spec 5.2 DATA row: the HDMI_MAI_DATA address — the DMA destination FIFO port —
         * already includes the window: 0x10_7C72_001C for HDMI0, 0x10_7C72_003C for HDMI1. */
        std::snprintf(name, sizeof(name), "5.2 DATA fifo address port %u", port);
        report(name, (port == 0u) ? 0x107C72001CULL : 0x107C72003CULL, calc::mai_reg_addr(port, 0x0Cu));
    }
    /* port >= 2 has no MAI window. */
    report("4.1 port 2 has no MAI window", 0ULL, calc::mai_reg_addr(2u, 0x00u));

    /* Spec 5.2 / 6.4: the HDMI_MAI_FMT word for every supported rate: AUDIO_FORMAT = 2
     * (LPCM) in [23:16], the 6.4 MAI rate code in [15:8], nothing else set. */
    for (size_t r = 0; r < calc::kRateCount; ++r) {
        const uint32_t fmt = calc::fmt_register_value(calc::kRates[r].hz);
        std::snprintf(name, sizeof(name), "5.2 FMT %u Hz AUDIO_FORMAT", calc::kRates[r].hz);
        report(name, 2u, (fmt >> 16) & 0xFFu);
        std::snprintf(name, sizeof(name), "5.2/6.4 FMT %u Hz SAMPLE_RATE", calc::kRates[r].hz);
        report(name, calc::kRates[r].mai_rate_code, (fmt >> 8) & 0xFFu);
        std::snprintf(name, sizeof(name), "5.2 FMT %u Hz exact word", calc::kRates[r].hz);
        report(name, (2u << 16) | (static_cast<uint32_t>(calc::kRates[r].mai_rate_code) << 8), fmt);
    }
    report("5.2 FMT unknown rate", 0u, calc::fmt_register_value(48001u));
}

/* ------------------------------------------------------------------ */
/* Spec 16.2: ACR N and CTS vectors.                                    */
/* ------------------------------------------------------------------ */

void test_acr_cts() {
    const uint64_t tmds[6] = {25200000ULL,  74250000ULL,  148500000ULL,
                              297000000ULL, 594000000ULL, 148351648ULL};
    const uint64_t expected[6][7] = {
        {25200u, 28000u, 25200u, 28000u, 25200u, 28000u, 25200u},
        {74250u, 82500u, 74250u, 82500u, 74250u, 82500u, 74250u},
        {148500u, 165000u, 148500u, 165000u, 148500u, 165000u, 148500u},
        {297000u, 330000u, 297000u, 330000u, 297000u, 330000u, 297000u},
        {594000u, 660000u, 594000u, 660000u, 594000u, 660000u, 594000u},
        {148352u, 164835u, 148352u, 164835u, 148352u, 164835u, 148352u},
    };
    char name[80];
    for (size_t t = 0; t < 6u; ++t) {
        for (size_t r = 0; r < 7u; ++r) {
            std::snprintf(name, sizeof(name), "16.2 CTS tmds=%llu fs=%u",
                          static_cast<unsigned long long>(tmds[t]), calc::kRates[r].hz);
            report(name, expected[t][r], calc::acr_cts(tmds[t], calc::kRates[r].hz, calc::kRates[r].hdmi_n));
        }
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.3: TMDS recovery from PHY/RM readback.                       */
/* ------------------------------------------------------------------ */

void test_tmds_recovery() {
    constexpr uint32_t kRefOk = 0x00002036u;  /* REFCLK_SEL_CMOS=1, REFFRQ=54 */
    constexpr uint32_t kKdivOk = 0x00000009u; /* BYPASS_EN=0, CLK0_SEL=2, KDIV=1 */

    struct valid_case {
        const char *name;
        uint32_t rm_offset;
        uint32_t vcoclk;
        uint64_t vco_hz;
        uint64_t tmds_hz;
    };
    const valid_case valid[5] = {
        {"480p", 0x95000000u, 0x00000424u, 9072000000ULL, 25200000ULL},
        {"720p60", 0x94A00000u, 0x0000040Cu, 8910000000ULL, 74250000ULL},
        {"1080p60", 0x94A00000u, 0x00000406u, 8910000000ULL, 148500000ULL},
        {"4K30", 0x94A00000u, 0x00000403u, 8910000000ULL, 297000000ULL},
        {"4K60", 0x9B800000u, 0x00000402u, 11880000000ULL, 594000000ULL},
    };
    char name[80];
    for (size_t i = 0; i < 5u; ++i) {
        const calc::phy_rm_readback rb = {kRefOk, kKdivOk, valid[i].vcoclk, valid[i].rm_offset};
        std::snprintf(name, sizeof(name), "16.3 %s VCO", valid[i].name);
        report(name, valid[i].vco_hz, calc::recover_vco_hz(rb));
        std::snprintf(name, sizeof(name), "16.3 %s TMDS", valid[i].name);
        report(name, valid[i].tmds_hz, calc::recover_tmds_hz(rb));
    }

    /* Invalid readback cases: all must return 0. */
    struct invalid_case {
        const char *name;
        uint32_t refclk;
        uint32_t post_kdiv;
        uint32_t vcoclk;
        uint32_t rm_offset;
    };
    const invalid_case invalid[9] = {
        {"OFFSET_ONLY==0", kRefOk, kKdivOk, 0x00000406u, 0x14A00000u},
        {"VCODIV_EN==0", kRefOk, kKdivOk, 0x00000006u, 0x94A00000u},
        {"VCODIV==0", kRefOk, kKdivOk, 0x00000400u, 0x94A00000u},
        {"BYPASS_EN==1", kRefOk, 0x00000019u, 0x00000406u, 0x94A00000u},
        {"KDIV!=1", kRefOk, 0x00000008u, 0x00000406u, 0x94A00000u},
        {"REFCLK_SEL_CMOS==0", 0x00000036u, kKdivOk, 0x00000406u, 0x94A00000u},
        {"REFFRQ!=54", 0x00002037u, kKdivOk, 0x00000406u, 0x94A00000u},
        {"VCO<8GHz", kRefOk, kKdivOk, 0x00000406u, 0x92000000u},
        {"VCO>12GHz", kRefOk, kKdivOk, 0x00000406u, 0x9C000000u},
    };
    for (size_t i = 0; i < 9u; ++i) {
        const calc::phy_rm_readback rb = {invalid[i].refclk, invalid[i].post_kdiv, invalid[i].vcoclk,
                                          invalid[i].rm_offset};
        std::snprintf(name, sizeof(name), "16.3 invalid %s", invalid[i].name);
        report(name, 0u, calc::recover_tmds_hz(rb));
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.4: IEC 60958 subframe and channel-status vectors.            */
/* ------------------------------------------------------------------ */

void test_subframes() {
    struct vec {
        int16_t sample;
        uint32_t frame;
        uint32_t channel;
        uint32_t hz; /* picks the IEC fs code */
        uint32_t expected;
    };
    const vec vectors[7] = {
        {0, 0u, 0u, 48000u, 0x00000008u},       {0, 2u, 0u, 48000u, 0xC0000002u},
        {23100, 0u, 0u, 48000u, 0x05A3C008u},   {-1, 1u, 1u, 48000u, 0x0FFFF004u},
        {1, 25u, 0u, 48000u, 0x40001002u},      {-32768, 33u, 1u, 44100u, 0x48000004u},
        {32767, 192u, 0u, 96000u, 0x87FFF008u},
    };
    char name[80];
    for (size_t i = 0; i < 7u; ++i) {
        const calc::rate_info *ri = calc::find_rate(vectors[i].hz);
        std::snprintf(name, sizeof(name), "16.4 subframe sample=%d frame=%u ch=%u hz=%u", vectors[i].sample,
                      vectors[i].frame, vectors[i].channel, vectors[i].hz);
        report(name, vectors[i].expected,
               calc::subframe_word(vectors[i].sample * 256, vectors[i].frame, vectors[i].channel,
                                   ri ? ri->iec_fs_code : 0u));
    }

    /* Even parity (bits [31:4]) across all 192 frames x 2 channels for varied samples. */
    const int16_t samples[8] = {0, 1, -1, 23100, -32768, 32767, 23100, -12345};
    for (size_t s = 0; s < 8u; ++s) {
        for (uint32_t frame = 0; frame < 192u; ++frame) {
            for (uint32_t ch = 0; ch < 2u; ++ch) {
                const uint32_t w = calc::subframe_word(samples[s] * 256, frame, ch, 0x2u);
                const uint32_t ones = __builtin_popcount(w >> 4);
                std::snprintf(name, sizeof(name), "16.4 parity s=%d f=%u c=%u", samples[s], frame, ch);
                report_bool(name, (ones & 1u) == 0u, true);
                const uint32_t preamble = calc::subframe_word(samples[s] * 256, frame, ch, 0x2u) & 0xFu;
                const uint32_t want_preamble = (ch != 0u) ? 0x4u : ((frame % 192u) == 0u ? 0x8u : 0x2u);
                std::snprintf(name, sizeof(name), "16.4 preamble s=%d f=%u c=%u", samples[s], frame, ch);
                report(name, want_preamble, preamble);
                std::snprintf(name, sizeof(name), "16.4 payload s=%d f=%u c=%u", samples[s], frame, ch);
                report(name, static_cast<uint16_t>(samples[s]), (w >> 12) & 0xFFFFu);
                std::snprintf(name, sizeof(name), "16.4 V/U bits s=%d f=%u c=%u", samples[s], frame, ch);
                report(name, 0u, (w >> 28) & 0x3u);
            }
        }
    }

    /* Channel-status byte 3 bits across frames 24-27 for all 7 rates. */
    for (size_t r = 0; r < calc::kRateCount; ++r) {
        for (uint32_t frame = 24u; frame < 28u; ++frame) {
            const uint32_t c = calc::subframe_c_bit(frame, calc::kRates[r].iec_fs_code);
            std::snprintf(name, sizeof(name), "16.4 cs byte3 frame=%u rate=%u", frame, calc::kRates[r].hz);
            report(name, (calc::kRates[r].iec_fs_code >> (frame % 8u)) & 1u, c);
        }
        /* Full channel-status block shape (spec 10.3). */
        const uint8_t b0 = calc::channel_status_byte(0u, calc::kRates[r].iec_fs_code);
        const uint8_t b1 = calc::channel_status_byte(8u, calc::kRates[r].iec_fs_code);
        const uint8_t b2 = calc::channel_status_byte(16u, calc::kRates[r].iec_fs_code);
        const uint8_t b4 = calc::channel_status_byte(32u, calc::kRates[r].iec_fs_code);
        const uint8_t b5 = calc::channel_status_byte(40u, calc::kRates[r].iec_fs_code);
        std::snprintf(name, sizeof(name), "16.4 cs byte0 rate=%u", calc::kRates[r].hz);
        report(name, 0x04u, b0);
        std::snprintf(name, sizeof(name), "16.4 cs byte1 rate=%u", calc::kRates[r].hz);
        report(name, 0u, b1);
        std::snprintf(name, sizeof(name), "16.4 cs byte2 rate=%u", calc::kRates[r].hz);
        report(name, 0u, b2);
        std::snprintf(name, sizeof(name), "16.4 cs byte3 rate=%u", calc::kRates[r].hz);
        report(name, calc::kRates[r].iec_fs_code,
               calc::channel_status_byte(24u, calc::kRates[r].iec_fs_code));
        std::snprintf(name, sizeof(name), "16.4 cs byte4 rate=%u", calc::kRates[r].hz);
        report(name, 0x02u, b4);
        std::snprintf(name, sizeof(name), "16.4 cs byte5 rate=%u", calc::kRates[r].hz);
        report(name, 0u, b5);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.5: Audio InfoFrame bytes and packed Packet RAM words.        */
/* ------------------------------------------------------------------ */

void test_infoframe() {
    uint8_t bytes[14];
    calc::audio_infoframe_bytes(bytes);
    const uint8_t want[14] = {0x84u, 0x01u, 0x0Au, 0x70u, 0x01u, 0x00u, 0x00u,
                              0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u};
    char name[80];
    for (size_t i = 0; i < 14u; ++i) {
        std::snprintf(name, sizeof(name), "16.5 infoframe byte %zu", i);
        report(name, want[i], bytes[i]);
    }
    uint32_t sum = 0;
    for (size_t i = 0; i < 14u; ++i)
        sum += bytes[i];
    report("16.5 infoframe checksum sum mod 256", 0u, sum & 0xFFu);

    uint32_t words[9];
    calc::infoframe_packet_words(words);
    report("16.5 word 0", 0x000A0184u, words[0]);
    report("16.5 word 1", 0x00000170u, words[1]);
    for (size_t i = 2; i < 9u; ++i) {
        std::snprintf(name, sizeof(name), "16.5 word %zu", i);
        report(name, 0u, words[i]);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.6: EDID CTA-861 SAD parsing.                                 */
/* ------------------------------------------------------------------ */

/* Fill a 128-byte base block: EDID header, `ext_count` in byte 126, and a checksum over
 * all 128 bytes. Spec 12.1 step 3 sums bytes 0..127 (byte 126 included) and step 4 reads
 * the extension count from byte 126 — so the count must be written *before* the checksum
 * is computed, never patched in afterwards. */
void fill_base_block(uint8_t *b, uint8_t ext_count, bool corrupt_header, bool corrupt_checksum) {
    for (size_t i = 0; i < 128u; ++i)
        b[i] = 0u;
    const uint8_t hdr[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (size_t i = 0; i < 8u; ++i)
        b[i] = hdr[i];
    b[126] = ext_count;
    if (corrupt_header) b[4] = 0x00u;
    uint32_t sum = 0u;
    for (size_t i = 0; i < 128u; ++i)
        sum += b[i];
    uint8_t cs = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
    if (corrupt_checksum) cs = static_cast<uint8_t>(cs ^ 0xFFu);
    b[127] = cs;
}

void fill_cta_block(uint8_t *b, uint8_t flags, uint8_t dtd_off, const uint8_t *dbc, size_t dbc_len,
                    bool corrupt_checksum) {
    for (size_t i = 0; i < 128u; ++i)
        b[i] = 0u;
    b[0] = 0x02u;
    b[2] = dtd_off;
    b[3] = flags;
    for (size_t i = 0; i < dbc_len; ++i)
        b[4u + i] = dbc[i];
    uint32_t sum = 0u;
    for (size_t i = 0; i < 127u; ++i)
        sum += b[i];
    uint8_t cs = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
    if (corrupt_checksum) cs = static_cast<uint8_t>(cs ^ 0xFFu);
    b[127] = cs;
}

uint32_t stereo16_rates(const uint8_t *edid, size_t length) {
    return calc::format_rates(calc::parse_edid_lpcm(edid, length), calc::kPcmFormats[0], 0u);
}

void make_edid(uint8_t *out, const uint8_t *cta_block) {
    fill_base_block(out, 1u, false, false); /* one extension block (spec 12.1 step 4) */
    if (cta_block) std::memcpy(out + 128u, cta_block, 128u);
}

void test_edid_parsing() {
    uint8_t edid[256];
    uint8_t cta[128];
    char name[80];

    /* 1. Basic Audio only: flags 0x40, empty DTD data block collection. */
    fill_cta_block(cta, 0x40u, 4u, nullptr, 0u, false);
    make_edid(edid, cta);
    report("16.6 basic audio only", 0x07u, stereo16_rates(edid, 256u));

    /* 2. Audio Data Block LPCM 2-ch 16-bit: header 0x23, SAD (0x09, 0x55, 0x01). */
    const uint8_t dbc2[4] = {0x23u, 0x09u, 0x55u, 0x01u};
    fill_cta_block(cta, 0x00u, 8u, dbc2, sizeof(dbc2), false);
    make_edid(edid, cta);
    report("16.6 LPCM 2-ch 16-bit SAD", 0x55u, stereo16_rates(edid, 256u));

    /* 3. Filtering non-16-bit and non-LPCM: header 0x26, SADs (09 7F 06) and (11 7F 01). */
    const uint8_t dbc3[7] = {0x26u, 0x09u, 0x7Fu, 0x06u, 0x11u, 0x7Fu, 0x01u};
    fill_cta_block(cta, 0x00u, 11u, dbc3, sizeof(dbc3), false);
    make_edid(edid, cta);
    report("16.6 filtered SADs", 0x00u, stereo16_rates(edid, 256u));

    /* 4. Mono LPCM ignored: SAD (08 7F 01). */
    const uint8_t dbc4[4] = {0x23u, 0x08u, 0x7Fu, 0x01u};
    fill_cta_block(cta, 0x00u, 8u, dbc4, sizeof(dbc4), false);
    make_edid(edid, cta);
    report("16.6 mono ignored", 0x00u, stereo16_rates(edid, 256u));

    /* 5. Rejection cases. */
    report("16.6 nullptr edid", 0u, stereo16_rates(nullptr, 256u));
    fill_base_block(edid, 0u, false, false);
    report("16.6 length 128", 0u, stereo16_rates(edid, 128u));
    fill_base_block(edid, 0u, true, false);
    report("16.6 corrupt base header", 0u, stereo16_rates(edid, 128u));
    fill_base_block(edid, 0u, false, true);
    report("16.6 bad base checksum", 0u, stereo16_rates(edid, 128u));
    fill_cta_block(cta, 0x40u, 4u, nullptr, 0u, true);
    make_edid(edid, cta);
    std::snprintf(name, sizeof(name), "16.6 bad CTA extension checksum");
    report(name, 0u, stereo16_rates(edid, 256u));
}

/* ------------------------------------------------------------------ */
/* Spec 16.7: float32-to-int16 conversion edge cases.                   */
/* ------------------------------------------------------------------ */

void test_float_conversion() {
    struct vec {
        const char *name;
        uint32_t bits;
        int16_t expected;
    };
    const vec vectors[16] = {
        {"+0.0f", 0x00000000u, 0},      {"-0.0f", 0x80000000u, 0},      {"+2^-17", 0x37000000u, 0},
        {"+2^-15", 0x38000000u, 1},     {"-2^-15", 0xB8000000u, -1},    {"+0.5f", 0x3F000000u, 16384},
        {"-0.5f", 0xBF000000u, -16384}, {"+0.75f", 0x3F400000u, 24576}, {"-0.75f", 0xBF400000u, -24576},
        {"+1.0f", 0x3F800000u, 32767},  {"-1.0f", 0xBF800000u, -32768}, {"+1.5f", 0x3FC00000u, 32767},
        {"-1.5f", 0xBFC00000u, -32768}, {"quiet NaN", 0x7FC00000u, 0},  {"signaling NaN", 0x7F800001u, 0},
        {"+Inf", 0x7F800000u, 32767},
    };
    char name[80];
    for (size_t i = 0; i < 16u; ++i) {
        std::snprintf(name, sizeof(name), "16.7 %s", vectors[i].name);
        ++g_checks;
        const int32_t actual = calc::output_sample(calc::mix_fixed(vectors[i].bits), 65536u, 16u, 0);
        if (actual != vectors[i].expected) {
            ++g_failures;
            std::printf("FAIL %s: expected %d, actual %d\n", name, vectors[i].expected, actual);
        }
    }
    /* -Inf completes the set. */
    ++g_checks;
    const int32_t neg_inf = calc::output_sample(calc::mix_fixed(0xFF800000u), 65536u, 16u, 0);
    if (neg_inf != -32768) {
        ++g_failures;
        std::printf("FAIL 16.7 -Inf: expected %d, actual %d\n", -32768, neg_inf);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.8: DMA40 control block and FDT route vectors.                */
/* ------------------------------------------------------------------ */

void test_control_block() {
    char name[80];
    calc::cb_words cbw = {};
    calc::cb_geometry geom = {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u};
    report_bool("16.8 valid CB geometry", true, calc::build_cb(geom, cbw));
    report("16.8 TI", 0x00009404u, cbw.ti);
    report("16.8 SRC", 0x00000000u, cbw.src);
    /* Default transfer attributes: wait_resp only -> SRCI carries just the ring
     * high byte and INC (no SIZE_128, no burst). */
    report("16.8 SRCI", 0x00001001u, cbw.srci);
    report("16.8 DEST", 0x7C72001Cu, cbw.dest);
    report("16.8 DESTI", 0x00000010u, cbw.desti);
    report("16.8 LEN", 0x00018000u, cbw.len);
    report("16.8 NEXT_CB", 0x08000C00u, cbw.next_cb);
    report("16.8 RESERVED", 0u, cbw.reserved);

    /* Spec 16.8 variant 1: the real BCM2712 Pi DT dmas cell 0x41FA000A — WIDE_SOURCE
     * (bit 24) and BURST (bit 30) set. SRCI gains SIZE_128 [14:13] = 2 and BOTH
     * SRCI and DESTI gain BURST_LENGTH = 3 [11:8] (4-beat bursts). */
    {
        calc::cb_geometry g = {0x100000000ULL,
                               0x18000ULL,
                               0x100018000ULL,
                               0x107C72001CULL,
                               10u,
                               true /* wait_resp */,
                               true /* wide_source */,
                               false /* wide_dest */,
                               true /* burst */};
        calc::cb_words w = {};
        report_bool("16.8 Pi-cell CB builds", true, calc::build_cb(g, w));
        report("16.8 Pi-cell TI (wait_resp)", 0x00009404u, w.ti);
        report("16.8 Pi-cell SRCI (SIZE_128 + 4-beat burst)", 0x00005301u, w.srci);
        report("16.8 Pi-cell DESTI (4-beat burst)", 0x00000310u, w.desti);
        report("16.8 Pi-cell SRC", 0x00000000u, w.src);
        report("16.8 Pi-cell DEST", 0x7C72001Cu, w.dest);
    }
    /* Spec 16.8 variant 2: the same cell with bit 30 clear (0x01FA000A) — burst
     * off but WIDE_SOURCE still on: SRCI = 0x5001, DESTI = 0x10. */
    {
        calc::cb_geometry g = {0x100000000ULL,
                               0x18000ULL,
                               0x100018000ULL,
                               0x107C72001CULL,
                               10u,
                               true /* wait_resp */,
                               true /* wide_source */,
                               false /* wide_dest */,
                               false /* burst */};
        calc::cb_words w = {};
        report_bool("16.8 no-burst CB builds", true, calc::build_cb(g, w));
        report("16.8 no-burst SRCI (SIZE_128, no burst)", 0x00005001u, w.srci);
        report("16.8 no-burst DESTI", 0x00000010u, w.desti);
    }
    /* WIDE_DEST (cell bit 25) maps into DESTI[14:13] = 2; a clear WAIT_FOR_WRITES
     * (cell bit 27) clears TI[2]. */
    {
        calc::cb_geometry g = {0x100000000ULL,
                               0x18000ULL,
                               0x100018000ULL,
                               0x107C72001CULL,
                               10u,
                               false /* no wait_resp */,
                               false /* wide_source */,
                               true /* wide_dest */,
                               false /* burst */};
        calc::cb_words w = {};
        report_bool("16.8 attribute CB builds", true, calc::build_cb(g, w));
        report("16.8 no-wait-resp TI", 0x00009400u, w.ti);
        report("16.8 wide-dest DESTI (SIZE_128 write)", 0x00004010u, w.desti);
        report("16.8 plain SRCI", 0x00001001u, w.srci);
    }

    struct invalid_case {
        const char *name;
        calc::cb_geometry geom;
    };
    const invalid_case invalid[8] = {
        {"zero ring", {0x0ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u}},
        {"zero CB", {0x100000000ULL, 0x18000ULL, 0x0ULL, 0x107C72001CULL, 10u}},
        {"zero FIFO", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x0ULL, 10u}},
        {"misaligned ring", {0x100000008ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u}},
        {"misaligned CB", {0x100000000ULL, 0x18000ULL, 0x100018010ULL, 0x107C72001CULL, 10u}},
        {"misaligned FIFO", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001EULL, 10u}},
        {"DREQ 0", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 0u}},
        {"DREQ 32", {0x100000000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 32u}},
    };
    for (size_t i = 0; i < 8u; ++i) {
        std::snprintf(name, sizeof(name), "16.8 invalid %s", invalid[i].name);
        report_bool(name, false, calc::cb_geometry_valid(invalid[i].geom));
        calc::cb_words rejected = {};
        report_bool(name, false, calc::build_cb(invalid[i].geom, rejected));
    }
    /* CB overlapping the ring. */
    const calc::cb_geometry overlap = {0x100000000ULL, 0x18000ULL, 0x100010000ULL, 0x107C72001CULL, 10u};
    report_bool("16.8 CB overlaps ring", false, calc::cb_geometry_valid(overlap));
    /* Ring crossing a 4 GiB boundary. */
    const calc::cb_geometry crosses = {0xFFFFF000ULL, 0x18000ULL, 0x100018000ULL, 0x107C72001CULL, 10u};
    report_bool("16.8 ring crosses 4 GiB boundary", false, calc::cb_geometry_valid(crosses));
}

/* ------------------------------------------------------------------ */
/* Spec 16.8: MAI FIFO threshold bounds and the stepping-specific       */
/* HDMI_MAI_THR packing (round 8: the DREQHIGH <= 32 - B ceiling and   */
/* the C0/D0 field layouts; the old round-7 default word 0x20103018    */
/* from the Pi log must unpack to a tuple validation rejects).         */
/* ------------------------------------------------------------------ */

void test_thresholds() {
    /* The implementer's default tuple (spec 7.2 constraint 4, justification in
     * NOTES.md "Round-8 fixes"): 8 / 16 / 24 / 28 satisfies
     * 1 <= PANICLOW <= PANICHIGH <= DREQLOW <= DREQHIGH <= 32 - B. */
    const calc::thr_fields def = calc::thr_default();
    report("16.8 thr_default panic_low", 8u, def.panic_low);
    report("16.8 thr_default panic_high", 16u, def.panic_high);
    report("16.8 thr_default dreq_low", 24u, def.dreq_low);
    report("16.8 thr_default dreq_high", 28u, def.dreq_high);
    report_bool("16.8 default tuple valid at B=4", true, calc::thr_valid(def, 4u));
    report_bool("16.8 default tuple valid at B=1", true, calc::thr_valid(def, 1u));

    /* C0 (hvs_version 0x53): 6-bit fields at shifts 0/8/16/24 in the order
     * DREQLOW | DREQHIGH | PANICLOW | PANICHIGH. */
    report("16.8 C0 pack default", 0x10081C18u, calc::thr_pack(def, false));
    const calc::thr_fields c0 = calc::thr_unpack(0x10081C18u, false);
    report("16.8 C0 unpack panic_low", def.panic_low, c0.panic_low);
    report("16.8 C0 unpack panic_high", def.panic_high, c0.panic_high);
    report("16.8 C0 unpack dreq_low", def.dreq_low, c0.dreq_low);
    report("16.8 C0 unpack dreq_high", def.dreq_high, c0.dreq_high);

    /* D0 (hvs_version 0x54): 7-bit fields at shifts 0/7/15/23. */
    report("16.8 D0 pack default", 0x08040E18u, calc::thr_pack(def, true));
    const calc::thr_fields d0 = calc::thr_unpack(0x08040E18u, true);
    report("16.8 D0 unpack panic_low", def.panic_low, d0.panic_low);
    report("16.8 D0 unpack panic_high", def.panic_high, d0.panic_high);
    report("16.8 D0 unpack dreq_low", def.dreq_low, d0.dreq_low);
    report("16.8 D0 unpack dreq_high", def.dreq_high, d0.dreq_high);

    /* The old round-7 default word observed in the Pi log (THR=0x20103018):
     * PANICLOW=16, PANICHIGH=32, DREQLOW=24, DREQHIGH=48. DREQHIGH=48 exceeds
     * the 32-entry FIFO ceiling (32 - B), so DREQ never deasserts and the
     * unpaced DMA overruns the FIFO — validation must reject the tuple. */
    const calc::thr_fields old7 = calc::thr_unpack(0x20103018u, false);
    report("16.8 round-7 word panic_low", 16u, old7.panic_low);
    report("16.8 round-7 word panic_high", 32u, old7.panic_high);
    report("16.8 round-7 word dreq_low", 24u, old7.dreq_low);
    report("16.8 round-7 word dreq_high", 48u, old7.dreq_high);
    report_bool("16.8 round-7 tuple rejected (DREQHIGH 48 > 28)", false, calc::thr_valid(old7, 4u));

    /* Spec 7.2 hard constraints: the DREQHIGH ceiling scales with B (31 at B=1,
     * 28 at B=4), PANICLOW >= 1, and the full ordering chain holds. */
    const calc::thr_fields dreq48 = {8u, 16u, 24u, 48u};
    report_bool("16.8 DREQHIGH=48 rejected at B=4", false, calc::thr_valid(dreq48, 4u));
    const calc::thr_fields dreq31 = {8u, 16u, 24u, 31u};
    report_bool("16.8 DREQHIGH=31 accepted at B=1", true, calc::thr_valid(dreq31, 1u));
    report_bool("16.8 DREQHIGH=31 rejected at B=4", false, calc::thr_valid(dreq31, 4u));
    const calc::thr_fields dreq32 = {8u, 16u, 24u, 32u};
    report_bool("16.8 DREQHIGH=32 rejected at B=1", false, calc::thr_valid(dreq32, 1u));
    const calc::thr_fields zero_panic = {0u, 16u, 24u, 28u};
    report_bool("16.8 PANICLOW=0 rejected", false, calc::thr_valid(zero_panic, 4u));
    const calc::thr_fields inverted_panic = {17u, 16u, 24u, 28u};
    report_bool("16.8 PANICLOW > PANICHIGH rejected", false, calc::thr_valid(inverted_panic, 4u));
    const calc::thr_fields panic_above_dreq = {8u, 25u, 24u, 28u};
    report_bool("16.8 PANICHIGH > DREQLOW rejected", false, calc::thr_valid(panic_above_dreq, 4u));
    const calc::thr_fields inverted_dreq = {8u, 16u, 28u, 24u};
    report_bool("16.8 DREQLOW > DREQHIGH rejected", false, calc::thr_valid(inverted_dreq, 4u));
    report_bool("16.8 burst_words 2 rejected", false, calc::thr_valid(def, 2u));
    report_bool("16.8 burst_words 0 rejected", false, calc::thr_valid(def, 0u));
}

/* Synthetic FDT builder for the route-parse vectors. */
struct fdt_builder {
    uint8_t buf[4096];
    uint32_t len = 0;
    uint8_t strings[512];
    uint32_t str_len = 0;

    uint32_t add_string(const char *s) {
        const uint32_t off = str_len;
        while (*s)
            strings[str_len++] = static_cast<uint8_t>(*s++);
        strings[str_len++] = 0;
        return off;
    }
    void be32(uint32_t v) {
        buf[len++] = static_cast<uint8_t>(v >> 24);
        buf[len++] = static_cast<uint8_t>(v >> 16);
        buf[len++] = static_cast<uint8_t>(v >> 8);
        buf[len++] = static_cast<uint8_t>(v);
    }
    void begin_node(const char *name) {
        be32(1u); /* FDT_BEGIN_NODE */
        while (*name)
            buf[len++] = static_cast<uint8_t>(*name++);
        buf[len++] = 0;
        len = (len + 3u) & ~3u;
    }
    void prop(uint32_t nameoff, const uint8_t *data, uint32_t size) {
        be32(3u); /* FDT_PROP */
        be32(size);
        be32(nameoff);
        for (uint32_t i = 0; i < size; ++i)
            buf[len++] = data[i];
        len = (len + 3u) & ~3u;
    }
    void end_node() { be32(2u); }

    /* Assemble the final blob: 40-byte header + structure + strings. The header layout must
     * satisfy firmware_fdt.hpp's reader (structure at +8, strings at +12, strings_size at +32,
     * structure_size at +36, version >= 17 at +20). */
    uint32_t finish(uint32_t *out_total) {
        const uint32_t struct_size = len;
        const uint32_t total = 40u + len + str_len;
        /* Shift the structure block after the 40-byte header (backwards copy avoids overlap). */
        for (uint32_t i = struct_size; i > 0; --i)
            buf[40u + i - 1u] = buf[i - 1u];
        for (uint32_t i = 0; i < str_len; ++i)
            buf[40u + struct_size + i] = strings[i];
        const uint32_t strings_off = 40u + struct_size;
        be32_at(0, 0xd00dfeedu);
        be32_at(4, total);
        be32_at(8, 40u);
        be32_at(12, strings_off);
        be32_at(16, 17u);
        be32_at(20, 17u); /* last_comp_version: reader requires >= 17 */
        be32_at(28, str_len);
        be32_at(32, str_len);     /* strings_size per the reader */
        be32_at(36, struct_size); /* structure_size per the reader */
        *out_total = total;
        return total;
    }
    void be32_at(uint32_t off, uint32_t v) {
        buf[off] = static_cast<uint8_t>(v >> 24);
        buf[off + 1] = static_cast<uint8_t>(v >> 16);
        buf[off + 2] = static_cast<uint8_t>(v >> 8);
        buf[off + 3] = static_cast<uint8_t>(v);
    }
};

void build_route_fdt(fdt_builder &b, uint32_t chan_mask, uint32_t dma_ref, uint32_t specifier, bool hdmi0) {
    const uint32_t off_compat = b.add_string("compatible");
    const uint32_t off_ph = b.add_string("phandle");
    const uint32_t off_cells = b.add_string("#dma-cells");
    const uint32_t off_mask = b.add_string("brcm,dma-channel-mask");
    const uint32_t off_dmas = b.add_string("dmas");

    b.begin_node("");    /* root (empty name: the FDT reader's depth-0 node) */
    b.begin_node("axi"); /* node names are relative to their parent in the FDT path */
    b.begin_node("dma@10600");
    {
        const char s[] = "brcm,bcm2712-dma";
        b.prop(off_compat, reinterpret_cast<const uint8_t *>(s),
               static_cast<uint32_t>(sizeof(s))); /* includes the NUL */
    }
    {
        const uint8_t ph[4] = {0u, 0u, 0u, 1u};
        b.prop(off_ph, ph, 4u);
    }
    {
        const uint8_t cells[4] = {0u, 0u, 0u, 1u}; /* #dma-cells = 1 */
        b.prop(off_cells, cells, 4u);
    }
    {
        const uint8_t mask[4] = {static_cast<uint8_t>(chan_mask >> 24), static_cast<uint8_t>(chan_mask >> 16),
                                 static_cast<uint8_t>(chan_mask >> 8), static_cast<uint8_t>(chan_mask)};
        b.prop(off_mask, mask, 4u);
    }
    b.end_node();
    b.end_node(); /* /axi */

    b.begin_node("soc@107c000000");
    b.begin_node(hdmi0 ? "hdmi@7c701400" : "hdmi@7c706400");
    {
        const char s[] = "brcm,bcm2712-hdmi0";
        const char s1[] = "brcm,bcm2712-hdmi1";
        const char *compat = hdmi0 ? s : s1;
        b.prop(off_compat, reinterpret_cast<const uint8_t *>(compat),
               static_cast<uint32_t>(std::strlen(compat) + 1u));
    }
    {
        /* dmas: two big-endian cells: the DMA40 phandle, then the request specifier. */
        uint8_t cell[8];
        cell[0] = static_cast<uint8_t>(dma_ref >> 24);
        cell[1] = static_cast<uint8_t>(dma_ref >> 16);
        cell[2] = static_cast<uint8_t>(dma_ref >> 8);
        cell[3] = static_cast<uint8_t>(dma_ref);
        /* The full 32-bit request specifier cell is passed through as-is (the
         * callers use the real BCM2712 Pi DT cells: 0x41FA000A for port 0,
         * 0x41FA0011 for port 1 — DREQ [4:0], QoS [19:16]=10, panic QoS
         * [23:20]=15, WIDE_SOURCE [24], BURST [30]). */
        cell[4] = static_cast<uint8_t>(specifier >> 24);
        cell[5] = static_cast<uint8_t>(specifier >> 16);
        cell[6] = static_cast<uint8_t>(specifier >> 8);
        cell[7] = static_cast<uint8_t>(specifier);
        b.prop(off_dmas, cell, 8u);
    }
    b.end_node();
    b.end_node(); /* /soc@107c000000 */
    b.end_node(); /* root */
}

void test_fdt_route() {
    char name[80];

    /* Valid route for port 0 with the real BCM2712 Pi DT cell 0x41FA000A:
     * DREQ 10, CS flags 0x00FA0000 (QoS + panic QoS only — bits 28/29 clear),
     * WIDE_SOURCE and BURST set, NO_WAIT_RESP clear (spec 16.8). */
    fdt_builder b = {};
    build_route_fdt(b, 0x07c0u, 1u, 0x41FA000Au, true);
    uint32_t total = 0;
    b.finish(&total);
    firmware::Tree tree(b.buf, total);
    calc::dma_route route = {};
    report_bool("16.8 FDT valid route port 0", true, calc::parse_dma_route(tree, 0u, route));
    report("16.8 FDT route DREQ", 10u, route.dreq);
    /* Only bits [23:16] and [29:28] of the DT cell map into CS (spec 9.5);
     * the Pi cell sets neither 28 nor 29, so CS carries just QoS + panic QoS. */
    report("16.8 FDT route CS flags", 0x00FA0000u, route.cs_flags);
    report("16.8 FDT route phandle", 1u, route.dma_ph);
    report_bool("16.8 FDT route WIDE_SOURCE", true, route.wide_source);
    report_bool("16.8 FDT route WIDE_DEST", false, route.wide_dest);
    report_bool("16.8 FDT route NO_WAIT_RESP", false, route.no_wait_resp);
    report_bool("16.8 FDT route BURST", true, route.burst);

    /* Valid route for port 1 with the real Pi cell 0x41FA0011 (DREQ 17).
     * dma_ref must equal the builder's phandle (1); the mismatched-phandle
     * rejection is covered by the dedicated vector below. */
    fdt_builder b1 = {};
    build_route_fdt(b1, 0x0fc0u, 1u, 0x41FA0011u, false);
    uint32_t total1 = 0;
    b1.finish(&total1);
    firmware::Tree tree1(b1.buf, total1);
    calc::dma_route route1 = {};
    report_bool("16.8 FDT valid route port 1", true, calc::parse_dma_route(tree1, 1u, route1));
    report("16.8 FDT port 1 DREQ", 17u, route1.dreq);
    report_bool("16.8 FDT port 1 BURST", true, route1.burst);
    report_bool("16.8 FDT port 1 WIDE_SOURCE", true, route1.wide_source);

    /* Channel 10 masked out. */
    fdt_builder bm = {};
    build_route_fdt(bm, 0x03ffu, 1u, 0x41FA000Au, true);
    uint32_t totalm = 0;
    bm.finish(&totalm);
    firmware::Tree treem(bm.buf, totalm);
    calc::dma_route routem = {};
    std::snprintf(name, sizeof(name), "16.8 FDT channel 10 masked out");
    report_bool(name, false, calc::parse_dma_route(treem, 0u, routem));

    /* Mismatched phandle in the dmas cell. */
    fdt_builder bp = {};
    build_route_fdt(bp, 0x07c0u, 2u, 0x41FA000Au, true);
    uint32_t totalp = 0;
    bp.finish(&totalp);
    firmware::Tree treep(bp.buf, totalp);
    calc::dma_route routep = {};
    std::snprintf(name, sizeof(name), "16.8 FDT mismatched phandle");
    report_bool(name, false, calc::parse_dma_route(treep, 0u, routep));

    /* DREQ 0. */
    fdt_builder bd = {};
    build_route_fdt(bd, 0x07c0u, 1u, 0x41FA0000u, true);
    uint32_t totald = 0;
    bd.finish(&totald);
    firmware::Tree treed(bd.buf, totald);
    calc::dma_route routed = {};
    std::snprintf(name, sizeof(name), "16.8 FDT DREQ 0");
    report_bool(name, false, calc::parse_dma_route(treed, 0u, routed));

    /* port >= 2. */
    std::snprintf(name, sizeof(name), "16.8 FDT port 2");
    report_bool(name, false, calc::parse_dma_route(tree, 2u, routem));
}

/* ------------------------------------------------------------------ */
/* Spec 9.5: pure decode of one 32-bit DT dmas request specifier.      */
/* ------------------------------------------------------------------ */

void test_dmas_cell_decode() {
    /* The real BCM2712 Pi DT cell for port 0 (bcm2712-rpi.dtsi). */
    const calc::dma_route pi0 = calc::decode_dmas_cell(0x41FA000Au);
    report("9.5 Pi cell 0x41FA000A dreq", 10u, pi0.dreq);
    report("9.5 Pi cell 0x41FA000A cs_flags", 0x00FA0000u, pi0.cs_flags);
    report_bool("9.5 Pi cell 0x41FA000A wide_source", true, pi0.wide_source);
    report_bool("9.5 Pi cell 0x41FA000A wide_dest", false, pi0.wide_dest);
    report_bool("9.5 Pi cell 0x41FA000A no_wait_resp", false, pi0.no_wait_resp);
    report_bool("9.5 Pi cell 0x41FA000A burst", true, pi0.burst);

    /* The same cell with bit 30 clear (no multi-beat burst). */
    const calc::dma_route noburst = calc::decode_dmas_cell(0x01FA000Au);
    report_bool("9.5 bit-30-clear cell burst", false, noburst.burst);
    report_bool("9.5 bit-30-clear cell wide_source", true, noburst.wide_source);
    report("9.5 bit-30-clear cell dreq", 10u, noburst.dreq);
    report("9.5 bit-30-clear cell cs_flags", 0x00FA0000u, noburst.cs_flags);

    /* Bit 27 set: omit the AXI write-response wait. */
    const calc::dma_route nwr = calc::decode_dmas_cell(0x49FA000Au);
    report_bool("9.5 bit-27 cell no_wait_resp", true, nwr.no_wait_resp);
    report_bool("9.5 bit-27 cell burst", true, nwr.burst);
    report_bool("9.5 bit-27 cell wide_source", true, nwr.wide_source);
    report("9.5 bit-27 cell dreq", 10u, nwr.dreq);

    /* Bit 25 set: 128-bit destination writes. */
    const calc::dma_route wd = calc::decode_dmas_cell(0x43FA000Au);
    report_bool("9.5 bit-25 cell wide_dest", true, wd.wide_dest);
    report_bool("9.5 bit-25 cell wide_source", true, wd.wide_source);
}

/* ------------------------------------------------------------------ */
/* Spec 16.9: loop-tracking, timestamp clamp, current-frame, rate.       */
/* All position vectors use N = 12,288 (N/2 = 6,144, late-tick          */
/* cross-check tolerance N/4 = 3,072).                                  */
/* ------------------------------------------------------------------ */

void test_loop_tracking() {
    constexpr uint32_t N = 12288u;
    char name[64];

    /* 16.9 table 1: forward-distance classification (normal tick, E < N/2). */
    struct fwd_row {
        const char *name;
        uint32_t last;
        uint32_t k;
        uint32_t d;
        calc::normal_tick_class cls;
        bool wraps;     /* the engine emits exactly one wrap timestamp */
        uint32_t new_l; /* L after the tick: k on progress/wrap, unchanged otherwise */
        uint32_t b;     /* backward distance on a reject (0 elsewhere) */
    };
    static const fwd_row fwd_rows[] = {
        {"16.9 fwd no-progress", 500u, 500u, 0u, calc::normal_tick_class::no_progress, false, 500u, 0u},
        {"16.9 fwd progress", 500u, 1200u, 700u, calc::normal_tick_class::progress, false, 1200u, 0u},
        {"16.9 fwd progress+wrap", 12000u, 200u, 488u, calc::normal_tick_class::wrap, true, 200u, 0u},
        {"16.9 fwd exact-wrap N-1->0", 12287u, 0u, 1u, calc::normal_tick_class::wrap, true, 0u, 0u},
        {"16.9 fwd upper-bound N/2-1", 1000u, 7143u, 6143u, calc::normal_tick_class::progress, false, 7143u,
         0u},
        {"16.9 fwd exact-N/2 boundary", 1000u, 7144u, 6144u, calc::normal_tick_class::reject, false, 1000u,
         6144u},
        {"16.9 fwd small-backward", 1000u, 990u, 12278u, calc::normal_tick_class::reject, false, 1000u, 10u},
        {"16.9 fwd backward-across-0", 5u, 12285u, 12280u, calc::normal_tick_class::reject, false, 5u, 8u},
    };
    for (const auto &r : fwd_rows) {
        const calc::normal_tick_class cls = calc::classify_normal_tick(r.last, r.k, N);
        std::snprintf(name, sizeof(name), "%s: d", r.name);
        report(name, r.d, calc::forward_distance(r.last, r.k, N));
        std::snprintf(name, sizeof(name), "%s: class", r.name);
        report(name, static_cast<uint64_t>(r.cls), static_cast<uint64_t>(cls));
        std::snprintf(name, sizeof(name), "%s: wraps", r.name);
        report_bool(name, r.wraps, cls == calc::normal_tick_class::wrap);
        /* The engine publishes L <- k only on genuine progress (progress or wrap);
         * no-progress and reject leave L untouched. */
        const bool advances =
            cls == calc::normal_tick_class::progress || cls == calc::normal_tick_class::wrap;
        std::snprintf(name, sizeof(name), "%s: new L", r.name);
        report(name, r.new_l, advances ? r.k : r.last);
        std::snprintf(name, sizeof(name), "%s: b", r.name);
        report(name, r.b,
               cls == calc::normal_tick_class::reject ? (N - calc::forward_distance(r.last, r.k, N)) : 0u);
    }

    /* 16.9 table 2: late-tick resolution (E >= N/2). */
    struct late_row {
        const char *name;
        uint32_t last;
        uint32_t k;
        uint64_t E;
        bool no_progress; /* d == 0: the engine takes the no-progress path */
        uint64_t q;
        uint64_t a_adv;
        bool accept;
        uint64_t w; /* wraps delivered; 0 when the reading is rejected */
        uint32_t new_l;
    };
    static const late_row late_rows[] = {
        {"16.9 late 0-wrap", 2000u, 10000u, 8000u, false, 0u, 8000u, true, 0u, 10000u},
        {"16.9 late 1-wrap", 8000u, 3712u, 8000u, false, 0u, 8000u, true, 1u, 3712u},
        {"16.9 late 2-wrap", 10000u, 2000u, 16600u, false, 1u, 16576u, true, 2u, 2000u},
        {"16.9 late stalled-DMA", 4000u, 4000u, 7680u, true, 0u, 0u, false, 0u, 4000u},
        {"16.9 late backward-glitch", 2000u, 1900u, 6500u, false, 0u, 12188u, false, 0u, 2000u},
    };
    for (const auto &r : late_rows) {
        const uint32_t d = calc::forward_distance(r.last, r.k, N);
        if (r.no_progress) {
            std::snprintf(name, sizeof(name), "%s: d == 0 (no progress)", r.name);
            report_bool(name, true, d == 0u);
            continue;
        }
        std::snprintf(name, sizeof(name), "%s: q", r.name);
        const uint64_t q = calc::late_tick_revolutions(r.E, d, N);
        report(name, r.q, q);
        std::snprintf(name, sizeof(name), "%s: A_adv", r.name);
        const uint64_t a_adv = q * N + d;
        report(name, r.a_adv, a_adv);
        std::snprintf(name, sizeof(name), "%s: accept", r.name);
        const bool accepted = calc::late_tick_accept(a_adv, r.E, N);
        report_bool(name, r.accept, accepted);
        std::snprintf(name, sizeof(name), "%s: w", r.name);
        const uint64_t w = accepted ? (q + ((r.k < r.last) ? 1u : 0u)) : 0u;
        report(name, r.w, w);
        std::snprintf(name, sizeof(name), "%s: new L", r.name);
        report(name, r.new_l, accepted ? r.k : r.last);
    }

    /* 16.9 table 3: loop timestamp clamp (strictly increasing, never in the future). */
    struct clamp_row {
        const char *name;
        uint64_t t_prev;
        uint64_t t_now;
        uint64_t t_raw;
        uint64_t expected;
    };
    static const clamp_row clamp_rows[] = {
        {"16.9 clamp normal-back-calc", 1000000u, 2000000u, 1800000u, 1800000u},
        {"16.9 clamp earlier-than-previous", 1000000u, 2000000u, 950000u, 1000001u},
        {"16.9 clamp equal-to-previous", 1000000u, 2000000u, 1000000u, 1000001u},
        {"16.9 clamp future", 1000000u, 2000000u, 2050000u, 2000000u},
        {"16.9 clamp degenerate now==prev", 1000000u, 1000000u, 999000u, 1000000u},
    };
    for (const auto &r : clamp_rows) {
        std::snprintf(name, sizeof(name), "%s", r.name);
        report(name, r.expected, calc::clamp_wrap_timestamp(r.t_prev, r.t_now, r.t_raw));
    }

    /* 16.9 table 4: current-frame selection (kSlotAudioCurrentFrame). */
    struct cur_row {
        const char *name;
        uint32_t last;
        uint32_t k;
        bool live;
        uint32_t expected;
    };
    static const cur_row cur_rows[] = {
        {"16.9 cur normal-advance", 1000u, 1300u, true, 1300u},
        {"16.9 cur equal-to-L", 1000u, 1000u, true, 1000u},
        {"16.9 cur backward-glitch", 1000u, 950u, true, 1000u},
        {"16.9 cur jump->=N/2", 1000u, 7144u, true, 1000u},
        {"16.9 cur wrapped-ahead-of-watchdog", 12000u, 100u, true, 12000u},
        {"16.9 cur unreadable-or-inactive", 1000u, 0u, false, 1000u},
    };
    for (const auto &r : cur_rows) {
        std::snprintf(name, sizeof(name), "%s", r.name);
        report(name, r.expected, calc::select_current_frame(r.last, r.k, r.live, N));
    }

    /* 16.9 table 5: measured ring consumption rate (row 6 forces the 128-bit path). */
    struct rate_row {
        const char *name;
        uint64_t frames;
        uint64_t dt_ns;
        uint64_t expected;
    };
    static const rate_row rate_rows[] = {
        {"16.9 rate 480k-in-10s", 480000u, 10000000000ull, 48000u},
        {"16.9 rate 960k-in-5s", 960000u, 5000000000ull, 192000u},
        {"16.9 rate 44.1k-in-1s", 44100u, 1000000000ull, 44100u},
        {"16.9 rate 480005-in-10s", 480005u, 10000000000ull, 48001u},
        {"16.9 rate dt-zero", 1000u, 0u, 0u},
        {"16.9 rate 128-bit-overflow", 48000000000ull, 1000000000000000ull, 48000u},
    };
    for (const auto &r : rate_rows) {
        std::snprintf(name, sizeof(name), "%s", r.name);
        report(name, r.expected, calc::consumption_rate(r.frames, r.dt_ns));
    }

    /* Direct shift-subtract 128/64 divider vectors. */
    {
        uint64_t rem = 0xDEADu;
        std::snprintf(name, sizeof(name), "16.9 div 100/7 quotient");
        report(name, 14u, calc::div_u128_by_u64(0u, 100u, 7u, &rem));
        std::snprintf(name, sizeof(name), "16.9 div 100/7 remainder");
        report(name, 2u, rem);
        std::snprintf(name, sizeof(name), "16.9 div 2^64/2 (top-bit numerator)");
        report(name, 9223372036854775808ull, calc::div_u128_by_u64(1u, 0u, 2u, nullptr));
        std::snprintf(name, sizeof(name), "16.9 div (2*2^64+5)/2^63 quotient");
        report(name, 4u, calc::div_u128_by_u64(2u, 5u, 1ull << 63, nullptr));
    }

    /* Overflow-safe E and back-calculated nanoseconds (spec 13.4 step 4; no 16.x table,
     * sanity vectors for the split-whole-seconds arithmetic). */
    {
        std::snprintf(name, sizeof(name), "13.4 E 3.5s@48k");
        report(name, 168000u, calc::expected_frames(3500000000ull, 48000u));
        std::snprintf(name, sizeof(name), "13.4 E 10^15 ns@192k (64-bit overflow row)");
        report(name, 192000000000ull, calc::expected_frames(1000000000000000ull, 192000u));
        std::snprintf(name, sizeof(name), "13.4 E sub-second remainder");
        report(name, 24000u, calc::expected_frames(500000000ull, 48000u));
        std::snprintf(name, sizeof(name), "13.4 frames->ns one ring @48k");
        report(name, 256000000ull, calc::frames_to_nanoseconds(12288u, 48000u));
        std::snprintf(name, sizeof(name), "13.4 frames->ns 5s+100f @48k");
        report(name, 5002083333ull, calc::frames_to_nanoseconds(48000u * 5u + 100u, 48000u));
    }
}

/* ------------------------------------------------------------------ */
/* Spec 16.10: software volume and mute vectors.                         */
/* ------------------------------------------------------------------ */

void test_volume_mute() {
    char name[64];

    /* 16.10 table 1: volume step -> Q0.16 gain mapping. The bottom-step row
     * (v=1), octave-boundary rows (v=16/48/88/96/144/152/160), and all 16
     * base-table rows at q=0 (v=161..176). */
    struct gain_row {
        uint32_t v;
        uint32_t expected;
    };
    static const gain_row gain_rows[] = {
        {0u, 0u},       {1u, 33u},      {16u, 64u},     {48u, 256u},    {88u, 1448u},
        {96u, 2048u},   {144u, 16384u}, {152u, 23171u}, {160u, 32768u}, {161u, 34219u},
        {162u, 35734u}, {163u, 37316u}, {164u, 38968u}, {165u, 40693u}, {166u, 42495u},
        {167u, 44376u}, {168u, 46341u}, {169u, 48393u}, {170u, 50535u}, {171u, 52773u},
        {172u, 55109u}, {173u, 57549u}, {174u, 60097u}, {175u, 62757u}, {176u, 65536u},
    };
    for (const auto &r : gain_rows) {
        std::snprintf(name, sizeof(name), "16.10 gain v=%u", r.v);
        report(name, r.expected, calc::volume_gain(r.v));
    }

    /* Strict monotonicity g(v-1) < g(v) for every v in [1, 176] (spec 13.9 / 16.10).
     * This covers every row of the 16-entry base table through the 11 octaves. */
    bool monotonic = true;
    for (uint32_t v = 1u; v <= 176u; ++v) {
        if (calc::volume_gain(v - 1u) >= calc::volume_gain(v)) {
            monotonic = false;
            break;
        }
    }
    report_bool("16.10 strict monotonicity over all 177 steps", true, monotonic);

    /* 16.10 table 2: sample scaling with symmetric round-half-away-from-zero and
     * saturation (5 samples x 6 gains: unity, -3 dB, -6 dB, -30 dB, the bottom
     * step's 33, and the muted/silent gain 0). */
    struct scale_row {
        int16_t s;
        int16_t exp_65536; /* vol 176, unity */
        int16_t exp_46341; /* vol 168, -3 dB */
        int16_t exp_32768; /* vol 160, -6 dB */
        int16_t exp_2048;  /* vol 96, -30 dB */
        int16_t exp_33;    /* vol 1, -66.0 dB */
        int16_t exp_0;     /* vol 0 or muted */
    };
    static const scale_row scale_rows[] = {
        {0, 0, 0, 0, 0, 0, 0},
        {1, 1, 1, 1, 0, 0, 0},
        {-1, -1, -1, -1, 0, 0, 0},
        {32767, 32767, 23170, 16384, 1024, 16, 0},
        {-32768, -32768, -23171, -16384, -1024, -17, 0},
    };
    for (const auto &r : scale_rows) {
        const uint32_t gains[6] = {65536u, 46341u, 32768u, 2048u, 33u, 0u};
        const int16_t expected[6] = {r.exp_65536, r.exp_46341, r.exp_32768, r.exp_2048, r.exp_33, r.exp_0};
        for (size_t i = 0; i < 6u; ++i) {
            std::snprintf(name, sizeof(name), "16.10 scale s=%d g=%u", static_cast<int>(r.s), gains[i]);
            report(name, static_cast<uint64_t>(static_cast<int32_t>(expected[i])),
                   static_cast<uint64_t>(
                       calc::output_sample(static_cast<int64_t>(r.s) * 65536, gains[i], 16u, 0)));
        }
    }

    /* Muted silence still carries valid IEC 60958 framing (16.10 bullet 1, matching
     * 16.4): scaled-to-zero samples encode as ordinary silence subframes. */
    std::snprintf(name, sizeof(name), "16.10 muted subframe frame0 ch0 @48k");
    report(name, 0x00000008u, calc::subframe_word(0, 0u, 0u, 0x2u));
    std::snprintf(name, sizeof(name), "16.10 muted subframe frame2 ch0 @48k");
    report(name, 0xC0000002u, calc::subframe_word(0, 2u, 0u, 0x2u));

    /* Spec 16.10 volume-while-muted: the engine keeps one atomic word — bits
     * [16:0] the unmuted Q0.16 gain, bit [31] the mute bit. A volume change
     * replaces the gain field and preserves the mute bit (the stored level
     * updates but the output stays silent); a mute change replaces only the
     * mute bit and preserves the gain field. Model both rules here:
     * vol 160, mute, then set 168 -> stored gain 46341 while still muted;
     * unmute then applies the stored 46341, not 32768. */
    {
        uint32_t word = calc::volume_gain(160u);               /* 32768, unmuted */
        word |= 0x80000000u;                                   /* mute */
        word = (word & 0x80000000u) | calc::volume_gain(168u); /* volume while muted */
        report_bool("16.10 volume-while-muted keeps the mute bit", (word & 0x80000000u) != 0u, true);
        report("16.10 volume-while-muted stores the new gain", calc::volume_gain(168u), word & 0x1FFFFu);
        word &= ~0x80000000u; /* unmute */
        report("16.10 unmute applies the stored gain", calc::volume_gain(168u), word);
    }

    /* The remaining 16.10 bullets (handler BadArgument rejection for volume -1/177
     * and mute -1/2, and the initial-value flush) are engine-level behaviours of
     * the value-change handlers in src/hdmi_audio_engine.cpp, exercised on
     * hardware; their pure math (volume_gain, output_sample) is covered above. */
}

/* ------------------------------------------------------------------ */
/* Spec 16.9: stall vs position-source fault classification sequences   */
/* (pure-function models of the round-8 watchdog tick logic, spec      */
/* 13.4 step 4/5).                                                      */
/* ------------------------------------------------------------------ */

void test_watchdog_sequences() {
    constexpr uint64_t kPring = 0x005D2E0000ULL;
    constexpr uint32_t kBring = 0x18000u;
    constexpr uint32_t N = 12288u;
    char name[64];

    /* 1. Moving-but-aliased (the Pi 5 unpaced sequence): every tick's raw
     * (A, LEN) tuple differs from the previous tick's snapshot, so raw_moved()
     * resets t_move every tick and the 50 ms stall timer can never fire — while
     * all five derived k values alias into apparent backward steps (d >= N/2)
     * against the accepted L = 1486 and the consecutive-reject counter reaches
     * the fault threshold of 5 on tick 5: a position-source fault, never a
     * DMA stall (round 7 misclassified this as a stall). */
    {
        struct pi_tick {
            uint64_t a;
            uint32_t len;
            uint32_t k;
            uint32_t d;
        };
        static const pi_tick ticks[5] = {
            {0x005D2F7A70ULL, 0x00000590u, 12110u, 10624u}, {0x005D2F6C50ULL, 0x000013B0u, 11658u, 10172u},
            {0x005D2F5ED0ULL, 0x00002130u, 11226u, 9740u},  {0x005D2F4C90ULL, 0x00003370u, 10642u, 9156u},
            {0x005D2F3A50ULL, 0x000045B0u, 10058u, 8572u},
        };
        uint64_t a_prev = 0x005D2E2E70ULL; /* the initial raw snapshot */
        uint32_t len_prev = 0x00015190u;
        uint32_t rejects = 0u;
        uint32_t L = 1486u;
        for (size_t i = 0; i < 5u; ++i) {
            const pi_tick &tk = ticks[i];
            std::snprintf(name, sizeof(name), "16.9 seq1 tick %zu derived k", i);
            report(name, tk.k, static_cast<uint32_t>((tk.a - kPring) / 8u));
            std::snprintf(name, sizeof(name), "16.9 seq1 tick %zu raw moved", i);
            report_bool(name, true, calc::raw_moved(tk.a, tk.len, false, a_prev, len_prev, kPring, kBring));
            a_prev = tk.a;
            len_prev = tk.len;
            std::snprintf(name, sizeof(name), "16.9 seq1 tick %zu forward d", i);
            report(name, tk.d, calc::forward_distance(L, tk.k, N));
            std::snprintf(name, sizeof(name), "16.9 seq1 tick %zu rejected", i);
            report_bool(name, true,
                        calc::classify_normal_tick(L, tk.k, N) == calc::normal_tick_class::reject);
            ++rejects;
            std::snprintf(name, sizeof(name), "16.9 seq1 tick %zu fault trigger", i);
            report_bool(name, i == 4u, calc::reject_count_fault(rejects, 5u));
        }
    }

    /* First readable tick of a stream (spec 13.4 step 4): motion is judged
     * against the parked state — a channel sitting at the ring head with the
     * full remaining count has not moved; any other readable position has. */
    report_bool("13.4 first tick parked", false,
                calc::raw_moved(kPring, kBring, true, 0u, 0u, kPring, kBring));
    report_bool("13.4 first tick off-head", true,
                calc::raw_moved(kPring + 8u, kBring - 8u, true, 0u, 0u, kPring, kBring));

    /* 2. Genuinely frozen DMA: (A, LEN) completely unchanged across polls
     * polled every 10 ms -> raw_moved() false every tick, t_move never
     * resets, the reading stays "no progress" (d = 0, never a reject and
     * never an invented wrap), and the stall fires at t - t_move >= 50 ms on
     * tick 5. */
    {
        const uint64_t a = 0x005D2E2E70ULL;
        const uint32_t len = 0x00015190u;
        const uint32_t L = 1486u;
        const uint64_t t_move = 0u; /* t_move = stream start, t = 0 ms */
        for (uint32_t tick = 1u; tick <= 5u; ++tick) {
            const uint64_t t_ms = static_cast<uint64_t>(tick) * 10u;
            std::snprintf(name, sizeof(name), "16.9 seq2 tick %u derived k", tick);
            report(name, 1486u, static_cast<uint32_t>((a - kPring) / 8u));
            std::snprintf(name, sizeof(name), "16.9 seq2 tick %u raw moved", tick);
            report_bool(name, false, calc::raw_moved(a, len, false, a, len, kPring, kBring));
            std::snprintf(name, sizeof(name), "16.9 seq2 tick %u no-progress", tick);
            report_bool(name, true,
                        calc::classify_normal_tick(L, 1486u, N) == calc::normal_tick_class::no_progress);
            std::snprintf(name, sizeof(name), "16.9 seq2 tick %u stall", tick);
            report_bool(name, tick == 5u, (t_ms - t_move) >= 50u);
        }
    }

    /* 3. Normal 48 kHz progress with one ring wrap: every 10 ms poll advances
     * 480 frames (3840 bytes); the wrap tick reads k = 192 from L = 12000 and
     * must classify as wrap (d = 480, exactly one wrap timestamp) — never as
     * reject, and the consecutive-reject counter stays 0 throughout. */
    {
        struct n_tick {
            uint64_t a;
            uint32_t len;
            uint32_t k;
        };
        static const n_tick ticks[3] = {
            {0x005D2E0F00ULL, 0x00017100u, 480u},
            {0x005D2E1E00ULL, 0x00016200u, 960u},
            {0x005D2E2D00ULL, 0x00015300u, 1440u},
        };
        uint32_t L = 0u;
        for (size_t i = 0; i < 3u; ++i) {
            std::snprintf(name, sizeof(name), "16.9 seq3 tick %zu derived k", i);
            report(name, ticks[i].k, static_cast<uint32_t>((ticks[i].a - kPring) / 8u));
            std::snprintf(name, sizeof(name), "16.9 seq3 tick %zu d", i);
            report(name, 480u, calc::forward_distance(L, ticks[i].k, N));
            std::snprintf(name, sizeof(name), "16.9 seq3 tick %zu progress", i);
            report_bool(name, true,
                        calc::classify_normal_tick(L, ticks[i].k, N) == calc::normal_tick_class::progress);
            L = ticks[i].k;
        }
        L = 12000u; /* the wrap tick: A = 0x005D2E0600, LEN = 0x00017A00 */
        std::snprintf(name, sizeof(name), "16.9 seq3 wrap derived k");
        report(name, 192u, static_cast<uint32_t>((0x005D2E0600ULL - kPring) / 8u));
        std::snprintf(name, sizeof(name), "16.9 seq3 wrap d");
        report(name, 480u, calc::forward_distance(L, 192u, N));
        std::snprintf(name, sizeof(name), "16.9 seq3 wrap class");
        report_bool(name, true, calc::classify_normal_tick(L, 192u, N) == calc::normal_tick_class::wrap);
    }
}

/* ------------------------------------------------------------------ */
/* Spec 10.4 / 16.9: the non-aliasing raw-rate probe.                  */
/* ------------------------------------------------------------------ */

void test_raw_rate_probe() {
    char name[64];

    /* 16.9 probe table, spec revision 7.1 (P_ring = 0x005D2E0000,
     * B_ring = 0x18000, BURST_LENGTH = 3 / SIZE_128 -> B_burst = 64 bytes,
     * burst-derived byte floor dB > 2 x B_burst = 128 bytes, target
     * T_probe = 750,000 ns, runaway ceiling R_raw > 4 x fs). The floor
     * argument below is the derived 2 x B_burst = 128, not a literal 64. */
    struct probe_row {
        const char *name;
        uint32_t fs;
        uint64_t a1;
        uint64_t a2;
        uint64_t db;
        uint64_t dt_ns;
        uint64_t rate;
        bool fault;
    };
    static const probe_row rows[8] = {
        /* Paced 48 kHz: one 64-byte burst inside the 750 µs window. Not a fault —
         * dB = 64 <= 128 (burst floor) and R_raw = 10,667 <= 192,000. */
        {"paced 48 kHz one burst", 48000u, 0x005D2E1000ULL, 0x005D2E1040ULL, 64u, 750000u, 10667u, false},
        /* Short-window single burst (2 µs instead of 750): R_raw would be 4,000,000,
         * but the burst floor dB = 64 <= 128 guards it — defense in depth against
         * timer-granularity edge cases. */
        {"short-window burst floor", 48000u, 0x005D2E1000ULL, 0x005D2E1040ULL, 64u, 2000u, 4000000u, false},
        /* Paced 48 kHz normal: 5 bursts (320 bytes) in 750 µs -> 53,333 fps. */
        {"paced 48 kHz normal", 48000u, 0x005D2E1000ULL, 0x005D2E1140ULL, 320u, 750000u, 53333u, false},
        /* Paced 32 kHz worst-case +1 quantization burst: 4 bursts (256 bytes) ->
         * 42,667 fps = 1.33 x fs, below the 4 x fs = 128,000 ceiling. */
        {"paced 32 kHz +1 quant", 32000u, 0x005D2E1000ULL, 0x005D2E1100ULL, 256u, 750000u, 42667u, false},
        /* Paced 192 kHz worst-case +1 quantization burst: 19 bursts (1,216 bytes) ->
         * 202,667 fps = 1.06 x fs, below the 4 x fs = 768,000 ceiling. */
        {"paced 192 kHz +1 quant", 192000u, 0x005D2E1000ULL, 0x005D2E14C0ULL, 1216u, 750000u, 202667u, false},
        /* Observed Pi 5 runaway (~6.4 MB/s, no wrap): 4,800 bytes in 750 µs ->
         * 800,000 fps > 192,000, and 4,800 > 128 -> position-source fault. */
        {"6.4 MB/s runaway", 48000u, 0x005D2E1000ULL, 0x005D2E22C0ULL, 4800u, 750000u, 800000u, true},
        /* 13 MB/s runaway across the ring wrap (13.06 MB/s): single-wrap advance
         * 9,792 bytes -> 1,632,000 fps -> position-source fault. */
        {"13 MB/s runaway wrap", 48000u, 0x005D2F7000ULL, 0x005D2E1640ULL, 9792u, 750000u, 1632000u, true},
        /* Zero elapsed time (dt_ns = 0): no measurement -> no fault. */
        {"zero elapsed time", 48000u, 0x005D2E1000ULL, 0x005D2E22C0ULL, 4800u, 0u, 0u, false},
    };
    for (const auto &r : rows) {
        std::snprintf(name, sizeof(name), "10.4 probe %s: dB", r.name);
        report(name, r.db, calc::probe_delta_bytes(r.a1, r.a2, 0x18000u));
        std::snprintf(name, sizeof(name), "10.4 probe %s: R_raw", r.name);
        report(name, r.rate, calc::raw_rate_frames_per_s(r.db, r.dt_ns));
        std::snprintf(name, sizeof(name), "10.4 probe %s: fault", r.name);
        report_bool(name, r.fault, calc::probe_runaway(r.db, r.dt_ns, r.fs, 128u, 4u));
    }

    /* Burst-derived probe floor (spec 10.4): 2 x B_burst with
     * B_burst = (1 + BURST_LENGTH) x B_beat — 128 bytes at BURST_LENGTH = 3 /
     * SIZE_128 (the Pi DT configuration), 32 bytes at BURST_LENGTH = 0 /
     * SIZE_128, 8 bytes at the smallest 1-beat / SIZE_32 geometry. */
    report("10.4 floor B=3/SIZE_128", 128u, calc::probe_floor_bytes(3u, 16u));
    report("10.4 floor B=0/SIZE_128", 32u, calc::probe_floor_bytes(0u, 16u));
    report("10.4 floor B=0/SIZE_32", 8u, calc::probe_floor_bytes(0u, 4u));
}

/* ------------------------------------------------------------------ */
/* Round 9: ACR N choice, resuming at a frame, software clock, ports.    */
/* ------------------------------------------------------------------ */

void test_keep_format() {
    /* entries: 0-2 stereo 16/20/24 bit, 3-5 5.1, 6-8 7.1; rate bits 0-6 = 32 44.1 48 88.2 96 176.4 192 kHz */
    uint32_t rates[calc::kPcmFormatCount] = {0x7Fu, 0u, 0x7Fu, 0x7Fu, 0u, 0u, 0x7Fu, 0u, 0u};
    const auto expect = [&](const char *name, uint32_t format, uint32_t hz, uint32_t want_format,
                            uint32_t want_hz) {
        const calc::format_choice c = calc::keep_format(rates, format, hz);
        report(name, want_format, c.format);
        report(name, want_hz, c.hz);
    };
    expect("keep: still offered", 6u, 192000u, 6u, 192000u);
    expect("keep: first choice", 0u, 0u, 0u, 48000u);
    rates[6] = 0x1Fu; /* the new mode has room for 7.1 up to 96 kHz */
    expect("keep: channels stay, rate drops", 6u, 192000u, 6u, 48000u);
    rates[6] = 0x18u;
    expect("keep: no 48 kHz", 6u, 192000u, 6u, 96000u);
    rates[6] = 0u;
    expect("keep: no room for 7.1", 6u, 48000u, 0u, 48000u);
    rates[0] = 0u;
    expect("keep: no 16 bit stereo", 6u, 48000u, 2u, 48000u);
    rates[2] = rates[3] = 0u;
    expect("keep: nothing offered", 3u, 48000u, 3u, 0u);
}

void test_acr_n_choice() {
    /* Clocks the recommended N divides well enough stay on it. */
    report("r9 N 148.5 MHz 48k", 6144u, calc::pick_acr_n(148500000u, 48000u, 6144u));
    report("r9 N 594 MHz 48k", 6144u, calc::pick_acr_n(594000000u, 48000u, 6144u));
    report("r9 N 148.5 MHz 44.1k", 6272u, calc::pick_acr_n(148500000u, 44100u, 6272u));
    report("r9 N 0 Hz falls back", 6144u, calc::pick_acr_n(0u, 48000u, 6144u));

    /* Specification 16.2a: the N/CTS pair programmed for every clock and rate. */
    struct acr_pair {
        uint32_t n, cts;
    };
    static const struct {
        uint32_t tmds;
        acr_pair pair[7]; /* 32, 44.1, 48, 88.2, 96, 176.4, 192 kHz */
    } rows[] = {
        {25174825u,
         {{12928u, 79458u},
          {18048u, 80491u},
          {10496u, 43007u},
          {36992u, 82489u},
          {18304u, 37500u},
          {74880u, 83488u},
          {18304u, 18750u}}},
        {25175000u,
         {{4096u, 25175u},
          {12032u, 53661u},
          {6144u, 25175u},
          {15744u, 35108u},
          {12288u, 25175u},
          {31488u, 35108u},
          {24576u, 25175u}}},
        {65000000u,
         {{4096u, 65000u},
          {6656u, 76644u},
          {6144u, 65000u},
          {13312u, 76644u},
          {12288u, 65000u},
          {26624u, 76644u},
          {24576u, 65000u}}},
        {74175824u,
         {{13568u, 245707u},
          {14464u, 190065u},
          {10880u, 131353u},
          {28928u, 190065u},
          {21760u, 131353u},
          {29056u, 95453u},
          {43136u, 130194u}}},
        {108000000u,
         {{4096u, 108000u},
          {6272u, 120000u},
          {6144u, 108000u},
          {12544u, 120000u},
          {12288u, 108000u},
          {25088u, 120000u},
          {24576u, 108000u}}},
        {148351648u,
         {{10752u, 389423u},
          {7296u, 191747u},
          {6016u, 145261u},
          {14464u, 190065u},
          {12416u, 149897u},
          {28928u, 190065u},
          {24448u, 147579u}}},
        {148500000u,
         {{4096u, 148500u},
          {6272u, 165000u},
          {6144u, 148500u},
          {12544u, 165000u},
          {12288u, 148500u},
          {25088u, 165000u},
          {24576u, 148500u}}},
        {241500000u,
         {{4096u, 241500u},
          {6016u, 257381u},
          {6144u, 241500u},
          {12160u, 260119u},
          {12288u, 241500u},
          {24320u, 260119u},
          {24576u, 241500u}}},
        {296703297u,
         {{5376u, 389423u},
          {7296u, 383494u},
          {6016u, 290522u},
          {14464u, 380130u},
          {12416u, 299794u},
          {28928u, 380130u},
          {24448u, 295158u}}},
        {297000000u,
         {{4096u, 297000u},
          {6272u, 330000u},
          {6144u, 297000u},
          {12544u, 330000u},
          {12288u, 297000u},
          {25088u, 330000u},
          {24576u, 297000u}}},
        {593406593u,
         {{3072u, 445055u},
          {5760u, 605517u},
          {6016u, 581044u},
          {11648u, 612245u},
          {12416u, 599588u},
          {23424u, 615609u},
          {24448u, 590316u}}},
        {594000000u,
         {{4096u, 594000u},
          {6272u, 660000u},
          {6144u, 594000u},
          {12544u, 660000u},
          {12288u, 594000u},
          {25088u, 660000u},
          {24576u, 594000u}}},
    };
    static const uint32_t rates[7] = {32000u, 44100u, 48000u, 88200u, 96000u, 176400u, 192000u};
    char label[80];
    for (const auto &row : rows) {
        for (uint32_t i = 0; i < 7u; ++i) {
            const uint32_t n = calc::pick_acr_n(row.tmds, rates[i], calc::find_rate(rates[i])->hdmi_n);
            std::snprintf(label, sizeof(label), "16.2a N %u/%u", row.tmds, rates[i]);
            report(label, row.pair[i].n, n);
            std::snprintf(label, sizeof(label), "16.2a CTS %u/%u", row.tmds, rates[i]);
            report(label, row.pair[i].cts, calc::acr_cts(row.tmds, rates[i], n));
        }
    }

    /* The rules on every common clock: a multiple of 128 inside the HDMI limits, 20-bit CTS, never further
     * off than the recommended N and never more than 1.7 ppm. */
    const uint32_t clocks[] = {25174825u,  25175000u,  25200000u,  65000000u,  74175824u,
                               74250000u,  108000000u, 148351648u, 148500000u, 241500000u,
                               296703297u, 297000000u, 593406593u, 594000000u};
    char name[80];
    for (uint32_t tmds : clocks) {
        for (const calc::rate_info &r : calc::kRates) {
            const uint32_t n = calc::pick_acr_n(tmds, r.hz, r.hdmi_n);
            const uint64_t cts = calc::acr_cts(tmds, r.hz, n);
            const uint64_t unit = 128ULL * r.hz;
            std::snprintf(name, sizeof(name), "r9 N limits %u/%u", tmds, r.hz);
            report_bool(name, true,
                        n % 128u == 0u && 1500ULL * n >= unit && 300ULL * n <= unit && cts < (1u << 20));
            /* rate the sink regenerates: tmds * n / (128 * cts); error in ppb */
            const auto ppb = [&](uint64_t nn) {
                const uint64_t c = calc::acr_cts(tmds, r.hz, static_cast<uint32_t>(nn));
                const double fs =
                    static_cast<double>(tmds) * static_cast<double>(nn) / (128.0 * static_cast<double>(c));
                const double e = (fs / r.hz - 1.0) * 1e9;
                return e < 0 ? -e : e;
            };
            std::snprintf(name, sizeof(name), "r9 N error %u/%u", tmds, r.hz);
            report_bool(name, true, ppb(n) <= ppb(r.hdmi_n) + 0.5 && ppb(n) <= 1705.0);
        }
    }
}

void test_clip_stats() {
    constexpr uint32_t N = 12288u;
    calc::clip_stats s = {};
    calc::clip_note(s, 300u, 2000u, 1500u, N); /* the first write of a cold start, 500 frames late */
    calc::clip_note(s, 311u, 2528u, 2528u, N); /* lead 0 is just in time */
    calc::clip_note(s, 322u, 12200u, 936u, N); /* 1024 ahead, across the wrap */
    report("r11 calls", 3u, s.calls);
    report("r11 late", 1u, s.late);
    report("r11 a late start is not steady", 0u, s.late_steady);
    report("r11 late by", 500u, s.max_late_by);
    report("r11 first late call", 1u, s.first_late_call);
    report("r11 first clip", 300u, s.first_clip_ms);
    report("r11 min lead keeps to writes in time", 0u, s.min_lead);
    report("r11 bin 0", 1u, s.bins[0]);
    report("r11 bin 1024", 1u, s.bins[6]);
    for (uint32_t ms = 330u; ms <= 1290u; ms += 10u)
        calc::clip_note(s, ms, 0u, 1000u, N);
    calc::clip_note(s, 1300u, 100u, 0u, N);
    report("r11 late 1000 ms in still counts as start", 0u, s.late_steady);
    calc::clip_note(s, 1310u, 100u, 0u, N);
    report("r11 late afterwards is steady", 1u, s.late_steady);
    report("r11 last late", 1310u, s.last_late_ms);
    report("r11 first late stays", 300u, s.first_late_ms);
    calc::clip_note(s, 5000u, 100u, 0u, N); /* after a pause writing begins anew */
    report("r11 late after a pause is a start", 1u, s.late_steady);
    report("r11 late total", 4u, s.late);
    uint32_t in_time = 0u;
    for (uint32_t b : s.bins)
        in_time += b;
    report("r11 every write is counted once", s.calls, in_time + s.late);
    calc::clip_stats edges = {};
    for (uint32_t i = 0; i < calc::kLeadBins; ++i) {
        calc::clip_note(edges, 1u, 0u, calc::kLeadBinFloor[i], N);
        report("r11 bin floor", 1u, edges.bins[i]);
    }
    report("r11 offset default", 512u, calc::pick_offset(0u, 512u, N));
    report("r11 offset override", 1024u, calc::pick_offset(1024u, 512u, N));
    report("r11 offset too large", 512u, calc::pick_offset(3073u, 512u, N));
}

void test_start_budget() {
    /* A start waits for the packet slot twice; whatever moment it fails at, the undo is over in time. */
    for (uint32_t fail_at = 0u; fail_at <= calc::kStartForwardMs; ++fail_at) {
        const uint32_t dma_ms =
            (calc::kDmaStartPolls + calc::kDmaDrainPolls + calc::kDmaIdlePolls) * calc::kDmaPollUs / 1000u;
        const uint32_t undo_from = fail_at + dma_ms;
        const uint32_t end = undo_from > calc::kStartUndoMs ? undo_from : calc::kStartUndoMs;
        if (end + 40u > calc::kStartLimitMs || undo_from + 50u > calc::kStartUndoMs) {
            report("r10 budget", 0u, fail_at);
            break;
        }
    }
    report("r10 worst start", 210u, calc::worst_start_ms(0u));
    report_bool("r10 worst start leaves 40 ms", true, calc::worst_start_ms(40u) <= 250u);
    report("r10 limit", 250u, calc::kStartLimitMs);
}

void test_resume_block() {
    constexpr uint32_t N = 12288u;
    report("r9 align 0", 0u, calc::align_resume_frame(0u, N));
    report("r9 align 1", 8u, calc::align_resume_frame(1u, N));
    report("r9 align 8", 8u, calc::align_resume_frame(8u, N));
    report("r9 align wraps", 0u, calc::align_resume_frame(12281u, N));

    calc::cb_geometry g = {};
    g.ring_phys = 0x5D2E0000u;
    g.ring_bytes = 98304u;
    g.cb_phys = 0x5D2F8000u;
    g.fifo_phys = 0x107C72001CULL;
    g.dreq = 10u;
    g.wide_source = true;
    g.burst = true;
    calc::cb_words cyc = {}, one = {};
    report_bool("r9 cyclic block", true, calc::build_cb(g, cyc));
    report_bool("r9 resume block", true, calc::build_resume_cb(g, 6000u, one));
    report("r9 resume src", 0x5D2E0000u + 48000u, one.src);
    report("r9 resume len", 98304u - 48000u, one.len);
    report("r9 resume links to the cyclic block", 0x5D2F8000u >> 5, one.next_cb);
    report_bool("r9 resume keeps attributes", true,
                one.ti == cyc.ti && one.srci == cyc.srci && one.dest == cyc.dest && one.desti == cyc.desti);
    report_bool("r9 resume rejects unaligned", false, calc::build_resume_cb(g, 6001u, one));
    report_bool("r9 resume rejects ring end", false, calc::build_resume_cb(g, N, one));
}

/* The software clock goes through the same loop tracking as the DMA position. Run the real sequence:
 * DMA until frame L, transport lost, software clock over several loops, transport joining again. */
void test_software_clock() {
    constexpr uint32_t N = 12288u;
    report("r9 soft at anchor", 100u, calc::soft_frame(100u, 0u, 48000u, N));
    report("r9 soft 10 ms", 580u, calc::soft_frame(100u, 10000000u, 48000u, N));
    report("r9 soft wraps", 0u, calc::soft_frame(12000u, 6000000u, 48000u, N));

    for (const calc::rate_info &r : calc::kRates) {
        const uint32_t anchor = 9000u;
        uint32_t last = anchor;
        uint64_t frames = 0u, wraps = 0u, t = 0u, t_prev_wrap = 0u;
        bool ok = true;
        for (uint32_t tick = 0u; tick < 1000u; ++tick) {
            t += 10000000u + (tick % 7u) * 311000u; /* jittered 10 ms polls */
            const uint32_t k = calc::soft_frame(anchor, t, r.hz, N);
            const auto cls = calc::classify_normal_tick(last, k, N);
            ok = ok && (cls == calc::normal_tick_class::progress || cls == calc::normal_tick_class::wrap);
            frames += calc::forward_distance(last, k, N);
            if (cls == calc::normal_tick_class::wrap) {
                ++wraps;
                const uint64_t t_wrap = t - calc::frames_to_nanoseconds(k, r.hz);
                ok = ok && t_wrap > t_prev_wrap;
                /* loops are one ring long to within a frame */
                if (wraps > 1u) {
                    const uint64_t period = calc::frames_to_nanoseconds(N, r.hz);
                    const uint64_t dt = t_wrap - t_prev_wrap;
                    const uint64_t slack = 1000000000ULL / r.hz + 2u;
                    ok = ok && dt + slack >= period && dt <= period + slack;
                }
                t_prev_wrap = t_wrap;
            }
            last = k;
        }
        char name[64];
        std::snprintf(name, sizeof(name), "r9 soft clock %u Hz progresses", r.hz);
        report_bool(name, true, ok);
        std::snprintf(name, sizeof(name), "r9 soft clock %u Hz frames", r.hz);
        report(name, calc::expected_frames(t, r.hz), frames);
        std::snprintf(name, sizeof(name), "r9 soft clock %u Hz loops", r.hz);
        report(name, (anchor + frames) / N, wraps);
        /* a DMA joining at the aligned position is forward progress for the next tick */
        const uint32_t joined = calc::align_resume_frame(calc::soft_frame(anchor, t, r.hz, N), N);
        const uint32_t next = (joined + r.hz / 100u) % N;
        const auto cls = calc::classify_normal_tick(last, next, N);
        std::snprintf(name, sizeof(name), "r9 soft clock %u Hz join", r.hz);
        report_bool(name, true,
                    cls == calc::normal_tick_class::progress || cls == calc::normal_tick_class::wrap);
    }

    report("r9 retry 1", 1000u, calc::retry_delay_ms(0u));
    report("r9 retry 2", 5000u, calc::retry_delay_ms(1u));
    report("r9 retry 3", 30000u, calc::retry_delay_ms(2u));
    report("r9 retry stops", 0u, calc::retry_delay_ms(3u));
}

void test_sinks_and_clip() {
    /* state words: bit 0 ready, bit 1 invalidated */
    const uint32_t none = 0u, ready = calc::sink_word_next_ready(0u), gone = ready | 2u;
    report("r9 first generation", 5u, ready);
    report("r9 reconnect clears and counts", 9u, calc::sink_word_next_ready(gone));
    report_bool("r9 invalidated is not ready", false, calc::sink_word_ready(gone));
    report("r9 port none", calc::kNoPort, calc::pick_port(calc::kNoPort, none, none));
    report("r9 port only one", 1u, calc::pick_port(0u, gone, ready));
    report("r9 port preferred of two", 1u, calc::pick_port(1u, ready, ready));
    report("r9 port preferred gone", 0u, calc::pick_port(1u, ready, gone));

    constexpr uint32_t N = 12288u;
    report_bool("r9 clip ahead", false, calc::clip_is_late(1000u, 1512u, N));
    report_bool("r9 clip ahead across the wrap", false, calc::clip_is_late(12200u, 100u, N));
    report_bool("r9 second part of a long write", false, calc::clip_is_late(3585u, 0u, N));
    report_bool("r9 clip behind", true, calc::clip_is_late(1512u, 1000u, N));
    report_bool("r9 clip behind across the wrap", true, calc::clip_is_late(100u, 12200u, N));

    report("r9 ramp start", 65536u, calc::ramp_gain(65536u, 0u, 0u, 256u));
    report("r9 ramp middle", 32768u, calc::ramp_gain(65536u, 0u, 128u, 256u));
    report("r9 ramp up", 16384u, calc::ramp_gain(0u, 65536u, 64u, 256u));
    report("r9 ramp done", 0u, calc::ramp_gain(65536u, 0u, 256u, 256u));
    report("r9 ramp flat", 1234u, calc::ramp_gain(1234u, 1234u, 3u, 256u));

    uint8_t edid[128] = {};
    char out[32];
    report_bool("r9 name absent", false, calc::edid_monitor_name(edid, 128u, out, sizeof(out)));
    report("r9 name absent is empty", 0u, static_cast<uint8_t>(out[0]));
    const uint8_t desc[18] = {0,   0,   0,   0xFC, 0,    'S', 'H', 'A', 'R',
                              'P', ' ', 'T', 'V',  '\n', ' ', ' ', ' ', ' '};
    std::memcpy(edid + 90, desc, sizeof(desc));
    report_bool("r9 name found", true, calc::edid_monitor_name(edid, 128u, out, sizeof(out)));
    report_bool("r9 name text", true, std::strcmp(out, "SHARP TV") == 0);
    report_bool("r9 name truncates", true,
                calc::edid_monitor_name(edid, 128u, out, 4u) && std::strcmp(out, "SHA") == 0);
    report_bool("r9 name short edid", false, calc::edid_monitor_name(edid, 127u, out, sizeof(out)));
    const uint64_t h = calc::edid_hash(edid, 128u);
    edid[12] ^= 1u; /* serial number */
    report_bool("r9 hash sees one bit", true, calc::edid_hash(edid, 128u) != h);
}

/* ------------------------------------------------------------------ */
/* Round 12: float mix to output samples.                               */
/* ------------------------------------------------------------------ */

uint32_t bits_of(float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

/* Runs `n` frames of one value through the conversion; the left channel's outputs come back. */
calc::mix_kind convert(const float *mix, uint32_t frames, uint32_t bits, uint32_t from, uint32_t to,
                       uint64_t &rng, int32_t *left, int32_t *right) {
    static uint32_t raw[2u * 65536u];
    std::memcpy(raw, mix, 2u * frames * sizeof(float));
    return calc::convert_mix(raw, frames, 2u, bits, from, to, frames < 256u ? frames : 256u, rng,
                             [&](uint32_t i, const int32_t *out) {
                                 left[i] = out[0];
                                 right[i] = out[1];
                             });
}

void test_bit_exact() {
    /* Every 24-bit and every 16-bit sample at full volume: float in, the same integer in the subframe. */
    uint32_t bad24 = 0u, bad16 = 0u, bad_slot = 0u;
    for (int32_t s = -(1 << 23); s < (1 << 23); ++s) {
        const int64_t v = calc::mix_fixed(bits_of(static_cast<float>(s) / 8388608.0f));
        const int32_t y = calc::output_sample(v, 65536u, 24u, 0);
        bad24 += y != s || calc::needs_rounding(v, 24u);
        const uint32_t w = calc::subframe_word(y, 1u, 0u, 0x2u);
        bad_slot += (static_cast<int32_t>(w << 4) >> 8) != s || (__builtin_popcount(w >> 4) & 1) != 0;
    }
    for (int32_t s = -32768; s < 32768; ++s) {
        const int64_t v = calc::mix_fixed(bits_of(static_cast<float>(s) / 32768.0f));
        bad16 += calc::output_sample(v, 65536u, 16u, 0) != s || calc::needs_rounding(v, 16u);
    }
    report("24-bit samples changed at full volume", 0u, bad24);
    report("24-bit samples changed in the subframe", 0u, bad_slot);
    report("16-bit samples changed at full volume", 0u, bad16);

    /* The same through the whole conversion, which must see that there is nothing to round. */
    static float mix[2u * 65536u];
    static int32_t left[65536u], right[65536u];
    for (int32_t s = -32768; s < 32768; ++s) {
        mix[2 * (s + 32768)] = static_cast<float>(s) / 32768.0f;
        mix[2 * (s + 32768) + 1] = static_cast<float>(-1 - s) / 32768.0f;
    }
    uint64_t rng = calc::kDitherSeed;
    report_bool("16-bit material is recognised", true,
                convert(mix, 65536u, 16u, 65536u, 65536u, rng, left, right) == calc::mix_kind::exact);
    uint32_t bad = 0u;
    for (int32_t s = -32768; s < 32768; ++s)
        bad += left[s + 32768] != s || right[s + 32768] != -1 - s;
    report("16-bit samples changed by the conversion", 0u, bad);
    report("no dither was drawn", calc::kDitherSeed, rng);
}

void test_dither() {
    static float mix[2u * 65536u];
    static int32_t left[65536u], right[65536u];
    uint64_t rng = calc::kDitherSeed;

    /* Between two steps the average is the input, and the error has the power of rounding plus triangular
     * dither, 1/12 + 1/6 of a step squared, wherever the input lies. Left and right are independent. */
    for (const double at : {0.0625, 0.25, 0.5, 0.8125, -0.3125, -1000.75}) {
        for (uint32_t i = 0; i < 2u * 65536u; ++i)
            mix[i] = static_cast<float>(at / 32768.0);
        report_bool("a value between steps is rounded", true,
                    convert(mix, 65536u, 16u, 65536u, 65536u, rng, left, right) == calc::mix_kind::rounded);
        double sum = 0, power = 0, cross = 0;
        for (uint32_t i = 0; i < 65536u; ++i) {
            const double l = left[i] - at, r = right[i] - at;
            sum += l, power += l * l, cross += l * r;
        }
        report_bool("dithered average", true, sum / 65536 < 0.01 && sum / 65536 > -0.01);
        report_bool("dithered error power", true, power / 65536 < 0.26 && power / 65536 > 0.24);
        report_bool("left and right independent", true, cross / 65536 < 0.01 && cross / 65536 > -0.01);
    }

    /* A quarter-step signal at low volume survives in the average instead of vanishing: 8 steps at -30 dB. */
    for (uint32_t i = 0; i < 2u * 65536u; ++i)
        mix[i] = 8.0f / 32768.0f;
    (void)convert(mix, 65536u, 16u, 2048u, 2048u, rng, left, right);
    double sum = 0;
    for (uint32_t i = 0; i < 65536u; ++i)
        sum += left[i];
    report_bool("8 steps at -30 dB average to a quarter", true, sum / 65536 < 0.26 && sum / 65536 > 0.24);

    /* Silence and mute are digital zero at any volume. */
    std::memset(mix, 0, sizeof(mix));
    report_bool("silence", true,
                convert(mix, 512u, 16u, 1448u, 1448u, rng, left, right) == calc::mix_kind::silent);
    uint32_t nonzero = 0u;
    for (uint32_t i = 0; i < 512u; ++i)
        nonzero += left[i] != 0 || right[i] != 0;
    mix[0] = 0.5f;
    report_bool("mute", true, convert(mix, 512u, 16u, 0u, 0u, rng, left, right) == calc::mix_kind::silent);
    for (uint32_t i = 0; i < 512u; ++i)
        nonzero += left[i] != 0 || right[i] != 0;
    report("noise in silence or mute", 0u, nonzero);

    /* Muting ramps down and ends at zero. */
    for (uint32_t i = 0; i < 1024u; ++i)
        mix[i] = 0.5f;
    (void)convert(mix, 512u, 16u, 65536u, 0u, rng, left, right);
    report_bool("mute starts from the old gain", true, left[0] > 16380 && left[0] < 16388);
    bool falling = true;
    for (uint32_t i = 1; i < 256u; ++i)
        falling = falling && left[i] < left[i - 1u];
    report_bool("mute ramps down", true, falling);
}

void test_full_scale() {
    /* Full volume reaches both ends of the range. Only a mix above full scale is limited, and only when the
     * volume does not bring it back below. */
    const auto out = [](float f, uint32_t gain) {
        return calc::output_sample(calc::mix_fixed(bits_of(f)), gain, 16u, 0);
    };
    report("top step", 32767u, static_cast<uint64_t>(out(32767.0f / 32768.0f, 65536u)));
    report_bool("bottom step", true, out(-1.0f, 65536u) == -32768);
    report("above full scale", 32767u, static_cast<uint64_t>(out(1.7f, 65536u)));
    report("1.5 at half volume is not clipped", 24576u, static_cast<uint64_t>(out(1.5f, 32768u)));
    report("31.0 at -30 dB is not clipped", 31744u, static_cast<uint64_t>(out(31.0f, 2048u)));
    report_bool("dither at the ends stays in range", true,
                calc::output_sample(calc::mix_fixed(bits_of(1.0f)), 65536u, 16u, 0xFFFFFFFFLL) == 32767 &&
                    calc::output_sample(calc::mix_fixed(bits_of(-1.0f)), 65536u, 16u, -0xFFFFFFFFLL) ==
                        -32768);
    report("infinity", static_cast<uint64_t>(calc::kMixLimit),
           static_cast<uint64_t>(calc::mix_fixed(0x7F800000u)));
    report("start volume, Q0.16", 23171u, calc::volume_gain(calc::kStartVolume));
    report("offset at 44.1 kHz", 512u, calc::offset_for_rate(512u, 44100u));
    report("offset at 96 kHz", 1024u, calc::offset_for_rate(512u, 96000u));
    report("offset at 192 kHz", 2048u, calc::offset_for_rate(512u, 192000u));
    report("silent frames do not count in the checksum", calc::kSentHashStart,
           calc::sent_hash(calc::kSentHashStart, 0, 0));
    /* the probe calculates the same number: malum-audio/probe/audio_probe.c */
    report("checksum of (1, -2)", 0u,
           calc::sent_hash(calc::kSentHashStart, 256, -512) ^
               ((calc::kSentHashStart ^ 0xFFFE00000100ULL) * 0x100000001B3ULL));
}

/* The one EDID audio block seen on the test TV: 2 channels, 32 / 44.1 / 48 kHz, 16 bit. */
void test_tv_edid() {
    uint8_t edid[256], cta[128];
    const uint8_t dbc[] = {0x48, 0x90, 0x05, 0x04, 0x03, 0x02, 0x07, 0x06, 0x01, 0x23,
                           0x09, 0x07, 0x01, 0x83, 0x01, 0x00, 0x00, 0xE3, 0x05, 0x03,
                           0x01, 0x67, 0x03, 0x0C, 0x00, 0x10, 0x00, 0xB8, 0x2D};
    fill_cta_block(cta, 0x71u, 33u, dbc, sizeof(dbc), false);
    make_edid(edid, cta);
    report("test TV rates", 0x07u, stereo16_rates(edid, 256u));

    /* 16-bit stereo gets no rate from a descriptor without the 16-bit flag, nor from one with more channels. */
    calc::lpcm_caps caps = calc::parse_edid_lpcm(edid, 256u);
    report("test TV descriptors", 2u, caps.count); /* basic audio flag and the descriptor */
    report("test TV speakers", 0x01u, caps.speakers);
    for (uint32_t n = 1; n < calc::kPcmFormatCount; ++n)
        report("test TV takes 16-bit stereo only", 0u, calc::format_rates(caps, calc::kPcmFormats[n], 3u));
    calc::add_test_descriptor(caps, 0x097F06u);
    report("no 16-bit flag, no rates", 0x07u, calc::usable_rates(caps, 0u));
    calc::add_test_descriptor(caps, 0x0F1401u);
    report("8-channel descriptor does not count for stereo", 0x07u, calc::usable_rates(caps, 0u));
    calc::add_test_descriptor(caps, 0x157F01u);
    calc::add_test_descriptor(caps, 0u);
    report("other codings and 0 are ignored", 4u, caps.count);
    for (int i = 0; i < 9; ++i)
        calc::add_test_descriptor(caps, 0x097F01u);
    report("descriptor list is bounded", calc::lpcm_caps::kMax, caps.count);
}

/* ------------------------------------------------------------------ */
/* Round 13: wider samples and more channels (spec section 19).         */
/* ------------------------------------------------------------------ */

uint32_t rates_of(const calc::lpcm_caps &caps, uint32_t channels, uint32_t bits, uint32_t unproven) {
    for (const calc::pcm_format &f : calc::kPcmFormats)
        if (f.channels == channels && f.bits == bits) return calc::format_rates(caps, f, unproven);
    return ~0u;
}

void test_wide_subframes() {
    /* 19.A item 6, 48 kHz: frames 32 to 35 carry the word length. The right channel differs in the preamble. */
    const struct {
        int32_t slot; /* sample at the top of the 24-bit slot */
        uint32_t bits, left[4];
    } v[] = {
        {0x5A3C7E, 24u, {0xC5A3C7E2u, 0xC5A3C7E2u, 0x05A3C7E2u, 0xC5A3C7E2u}},
        {-0x800000, 24u, {0x48000002u, 0x48000002u, 0x88000002u, 0x48000002u}},
        {-1, 24u, {0xCFFFFFF2u, 0xCFFFFFF2u, 0x0FFFFFF2u, 0xCFFFFFF2u}},
        {1, 24u, {0x40000012u, 0x40000012u, 0x80000012u, 0x40000012u}},
        {0x5A3C70, 20u, {0x85A3C702u, 0x45A3C702u, 0x85A3C702u, 0x45A3C702u}},
        {-0x800000, 20u, {0x88000002u, 0x48000002u, 0x88000002u, 0x48000002u}},
        {-16, 20u, {0x0FFFFF02u, 0xCFFFFF02u, 0x0FFFFF02u, 0xCFFFFF02u}},
        {16, 20u, {0x80000102u, 0x40000102u, 0x80000102u, 0x40000102u}},
    };
    for (const auto &x : v)
        for (uint32_t f = 0; f < 4u; ++f) {
            report("19.A left", x.left[f], calc::subframe_word(x.slot, 32u + f, 0u, 0x2u, x.bits));
            report("19.A right", x.left[f] ^ 6u, calc::subframe_word(x.slot, 32u + f, 1u, 0x2u, x.bits));
        }

    /* 19.E item 6, preamble set P: 8 channels, channel i carries 0x111111 * (i + 1). */
    const uint32_t frame0[8] = {0x01111118u, 0x02222224u, 0x03333334u, 0x04444444u,
                                0x05555554u, 0x06666664u, 0x07777774u, 0x08888884u};
    for (uint32_t c = 0; c < 8u; ++c) {
        const int32_t slot = static_cast<int32_t>(0x111111u * (c + 1u));
        report("19.E frame 0", frame0[c], calc::subframe_word(slot, 0u, c, 0x2u, 24u));
        report("19.E frame 1", c == 0u ? 0x01111112u : frame0[c],
               calc::subframe_word(slot, 1u, c, 0x2u, 24u));
    }
}

void test_multichannel_infoframe() {
    /* 19.D item 4 */
    const struct {
        uint32_t channels, words[3];
    } v[] = {{6u, {0x000A0184u, 0x00000561u, 0x0000000Bu}}, {8u, {0x000A0184u, 0x00000757u, 0x00000013u}}};
    for (const auto &x : v) {
        uint32_t words[9];
        calc::infoframe_packet_words(words, x.channels);
        for (uint32_t i = 0; i < 9u; ++i)
            report("19.D InfoFrame word", i < 3u ? x.words[i] : 0u, words[i]);
    }
}

void test_offered_formats() {
    uint8_t edid[256], cta[128];
    /* A receiver: stereo to 192 kHz and 8 channels to 192 kHz at every size, 6 channels to 48 kHz at 16 bit;
     * AC-3; 7.1 speakers with the surround pair where older revisions of CTA-861 have it. */
    uint8_t dbc[] = {0x2C, 0x09, 0x7F, 0x07, 0x0F, 0x7F, 0x07, 0x0D, 0x07,
                     0x01, 0x15, 0x07, 0x50, 0x83, 0x4F, 0x00, 0x00};
    const auto parse = [&] {
        fill_cta_block(cta, 0x40u, 4u + sizeof(dbc), dbc, sizeof(dbc), false);
        make_edid(edid, cta);
        return calc::parse_edid_lpcm(edid, 256u);
    };
    calc::lpcm_caps caps = parse();
    report("receiver speakers", 0x4Fu, caps.speakers);
    report("stereo 16 bit", 0x7Fu, rates_of(caps, 2u, 16u, 0u));
    report("5.1 16 bit", 0x07u, rates_of(caps, 6u, 16u, 0u));
    report("7.1 16 bit, unproven rates off", 0x1Fu, rates_of(caps, 8u, 16u, 0u));
    report("7.1 16 bit, all rates", 0x7Fu, rates_of(caps, 8u, 16u, calc::kUnprovenFast));
    report("7.1 24 bit off", 0u, rates_of(caps, 8u, 24u, calc::kUnprovenFast));
    report("7.1 24 bit", 0x1Fu, rates_of(caps, 8u, 24u, calc::kUnprovenWide));
    report("5.1 24 bit is not listed", 0u, rates_of(caps, 6u, 24u, 3u));
    report("stereo 20 bit", 0x7Fu, rates_of(caps, 2u, 20u, calc::kUnprovenWide));
    report("stereo 24 bit off", 0u, rates_of(caps, 2u, 24u, 0u));

    dbc[14] = 0x47u, dbc[15] = 0x08u; /* the surround pair as revision G names it */
    caps = parse();
    report("7.1 with LS/RS", 0x1Fu, rates_of(caps, 8u, 16u, 0u));
    dbc[14] = 0x07u;
    caps = parse();
    report("no rear pair, no 7.1", 0u, rates_of(caps, 8u, 16u, 0u));
    report("5.1 stays", 0x07u, rates_of(caps, 6u, 16u, 0u));
    dbc[13] = 0xA3u; /* no speaker block at all */
    caps = parse();
    report("no speaker block, no 5.1", 0u, rates_of(caps, 6u, 16u, 0u));
    report("no speaker block, stereo", 0x7Fu, rates_of(caps, 2u, 16u, 0u));

    calc::lpcm_caps test = {};
    calc::add_test_descriptor(test, 0x4F0F7F07u);
    report("test descriptor brings its speakers", 0x7Fu, rates_of(test, 8u, 24u, 3u));
    report("and is not one for stereo", 0u, rates_of(test, 2u, 16u, 3u));
}

void test_multichannel_path() {
    /* The LFE goes before the centre on the wire, everything else keeps its place. */
    const uint32_t order[8] = {0u, 1u, 3u, 2u, 4u, 5u, 6u, 7u};
    for (uint32_t s = 0; s < 8u; ++s) {
        report("7.1 channel order", order[s], calc::channel_in_slot(s, 8u));
        if (s < 6u) report("5.1 channel order", order[s], calc::channel_in_slot(s, 6u));
        if (s < 2u) report("stereo channel order", s, calc::channel_in_slot(s, 2u));
    }

    /* Bit-exact at 24 bit with every channel count. */
    for (const uint32_t ch : {2u, 6u, 8u}) {
        static uint32_t mix[8u * 4096u];
        uint64_t rng = calc::kDitherSeed;
        std::vector<int32_t> in(ch * 4096u);
        for (uint32_t i = 0; i < ch * 4096u; ++i) {
            in[i] = static_cast<int32_t>(static_cast<uint32_t>(calc::dither_next(rng))) >> 8;
            mix[i] = bits_of(static_cast<float>(in[i]) / 8388608.0f);
        }
        uint32_t bad = 0u, frames = 0u;
        const calc::mix_kind kind = calc::convert_mix(mix, 4096u, ch, 24u, 65536u, 65536u, 256u, rng,
                                                      [&](uint32_t i, const int32_t *out) {
                                                          ++frames;
                                                          for (uint32_t c = 0; c < ch; ++c)
                                                              bad += out[c] != in[i * ch + c];
                                                      });
        report_bool("24-bit material is recognised", true, kind == calc::mix_kind::exact);
        report("24-bit samples changed by the conversion", 0u, bad);
        report("frames converted", 4096u, frames);
    }

    for (const int32_t s : {1, -2, 0x5A3C7E, -0x800000})
        report("sample read back from a subframe", static_cast<uint32_t>(s) & 0xFFFFFFu,
               static_cast<uint32_t>(calc::slot_of(calc::subframe_word(s, 5u, 1u, 0x2u, 24u))));

    /* A join in mid ring with 24 and 32 bytes per frame. */
    calc::cb_geometry g = {};
    g.ring_phys = 0x10000000u, g.cb_phys = 0x10100000u, g.fifo_phys = 0x107C72001CULL, g.dreq = 10u;
    for (const uint32_t bytes : {24u, 32u}) {
        g.ring_bytes = 12288u * bytes;
        calc::cb_words w = {};
        report_bool("resume block", true, calc::build_resume_cb(g, 1000u, w, bytes));
        report("resume source", 0x10000000u + 1000u * bytes, w.src);
        report("resume length", (12288u - 1000u) * bytes, w.len);
        report("resume source is aligned", 0u, w.src & 15u);
    }
    /* the runaway probe counts frames, not stereo frames: 192 kHz for 750 us is 144 frames */
    report("rate of an 8-channel ring", 192000u, calc::raw_rate_frames_per_s(144u * 32u, 750000u, 32u));
    report_bool("8 channels at 192 kHz are no runaway", false,
                calc::probe_runaway(144u * 32u, 750000u, 32000u + 160000u, 128u, 4u, 32u));
}

/* The highest rate that fits, 0 when none does. */
uint32_t top_rate(const calc::lpcm_caps &caps, uint64_t tmds_hz, uint32_t channels) {
    uint32_t top = 0u;
    for (const calc::rate_info &r : calc::kRates)
        if (calc::format_fits(caps, tmds_hz, channels, r.hz)) top = r.hz;
    return top;
}

void test_blanking() {
    /* The table of 19.H, first figure of each pair, with the timing taken from the monitor's descriptors. */
    const struct {
        uint32_t clock_hz, h_total, h_blank, multi, stereo;
    } v[] = {{25174825u, 800u, 160u, 48000u, 192000u},    {27000000u, 858u, 138u, 48000u, 192000u},
             {74250000u, 1650u, 370u, 192000u, 192000u},  {74250000u, 2750u, 830u, 192000u, 192000u},
             {148500000u, 2200u, 280u, 192000u, 192000u}, {297000000u, 4400u, 560u, 192000u, 192000u},
             {241500000u, 2720u, 160u, 96000u, 192000u},  {522614000u, 3920u, 80u, 0u, 48000u}};
    const calc::lpcm_caps none = {};
    for (const auto &x : v) {
        const uint32_t clock = (x.clock_hz + 5000u) / 10000u, active = x.h_total - x.h_blank;
        const uint8_t d[5] = {static_cast<uint8_t>(clock), static_cast<uint8_t>(clock >> 8),
                              static_cast<uint8_t>(active), static_cast<uint8_t>(x.h_blank),
                              static_cast<uint8_t>((active >> 8) << 4 | x.h_blank >> 8)};
        calc::lpcm_caps caps = {};
        calc::add_timing(caps, d);
        report("descriptor line length", x.h_total, caps.timings[0].h_total);
        report("descriptor blanking", x.h_blank, caps.timings[0].h_blank);
        for (const uint32_t ch : {6u, 8u})
            report("19.H, 6 and 8 channels", x.multi, top_rate(caps, x.clock_hz, ch));
        /* stereo at 48 kHz is always allowed, also where the table with HDMI's full reserve has none */
        report("19.H, 2 channels", x.stereo, top_rate(caps, x.clock_hz, 2u));
        const bool cta = x.clock_hz != 241500000u && x.clock_hz != 522614000u;
        report("without descriptor, 8 channels", cta ? x.multi : 0u, top_rate(none, x.clock_hz, 8u));
        report("without descriptor, 2 channels", cta ? 192000u : 48000u, top_rate(none, x.clock_hz, 2u));
    }
    report("1080p at 59.94 Hz", 192000u, top_rate(none, 148351648u, 8u));
    report("2160p at 60 Hz", 192000u, top_rate(none, 594000000u, 8u));

    /* Two timings with one clock: the tighter one decides. Found in the base block and in the extension. */
    uint8_t edid[256], cta[128];
    const uint8_t roomy[5] = {0x02, 0x3A, 0x80, 0x18, 0x71}, tight[5] = {0x02, 0x3A, 0x80, 0x50, 0x70};
    fill_cta_block(cta, 0x40u, 4u, nullptr, 0u, false);
    std::memcpy(cta + 4, tight, sizeof(tight));
    cta[127] = 0u;
    uint32_t sum = 0u;
    for (const uint8_t x : cta)
        sum += x;
    cta[127] = static_cast<uint8_t>(256u - (sum & 0xFFu));
    make_edid(edid, cta);
    std::memcpy(edid + 54, roomy, sizeof(roomy));
    edid[127] = 0u, sum = 0u;
    for (int i = 0; i < 128; ++i)
        sum += edid[i];
    edid[127] = static_cast<uint8_t>(256u - (sum & 0xFFu));
    const calc::lpcm_caps caps = calc::parse_edid_lpcm(edid, 256u);
    report("timings found", 2u, caps.timing_count);
    report("the tighter timing decides", 0u, top_rate(caps, 148500000u, 8u));
}

} // namespace

/* Ported from Pectin (github.com/Cosmo/pectin, e10faa11) by FynnHicken; MIT license. */
static_assert(calc::resolve_dreq(0u, 0x53u, 10u) == 10u);
static_assert(calc::resolve_dreq(1u, 0x53u, 17u) == 17u);
static_assert(calc::resolve_dreq(0u, 0x54u, 10u) == 12u);
static_assert(calc::resolve_dreq(1u, 0x54u, 17u) == 13u);
static_assert(calc::resolve_dreq(0u, 0x54u, 12u) == 12u);
static_assert(calc::resolve_dreq(1u, 0x54u, 13u) == 13u);
static_assert(calc::resolve_dreq(0u, 0x54u, 17u) == 17u);
static_assert(calc::resolve_dreq(1u, 0x54u, 10u) == 10u);

int main() {
    test_blanking();
    test_wide_subframes();
    test_multichannel_infoframe();
    test_offered_formats();
    test_multichannel_path();
    test_bit_exact();
    test_dither();
    test_full_scale();
    test_tv_edid();
    test_keep_format();
    test_acr_n_choice();
    test_start_budget();
    test_clip_stats();
    test_resume_block();
    test_software_clock();
    test_sinks_and_clip();
    test_rate_table();
    test_mai_window();
    test_acr_cts();
    test_tmds_recovery();
    test_subframes();
    test_infoframe();
    test_edid_parsing();
    test_float_conversion();
    test_control_block();
    test_thresholds();
    test_fdt_route();
    test_dmas_cell_decode();
    test_loop_tracking();
    test_watchdog_sequences();
    test_raw_rate_probe();
    test_volume_mute();
    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0 ? 1 : 0;
}