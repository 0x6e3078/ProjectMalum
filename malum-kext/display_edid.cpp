// Adapted from pectin b428f5c, platform/bcm2712/vc_mailbox.cpp.
#include "display_edid.hpp"

namespace malum::mbox {
namespace {
bool edid_block_checksum_ok(const uint8_t block[128]) noexcept {
    uint8_t sum = 0u;
    for (uint32_t i = 0; i < 128u; ++i)
        sum = static_cast<uint8_t>(sum + block[i]);
    return sum == 0u;
}

bool edid_block0_header_ok(const uint8_t block[128]) noexcept {
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (uint32_t i = 0; i < 8u; ++i) {
        if (block[i] != kHeader[i]) return false;
    }
    return edid_block_checksum_ok(block);
}

void edid_add_timing_full(EdidMode &out, const EdidTiming &t) noexcept {
    if (t.width < 640u || t.width > 4096u || t.height < 480u || t.height > 2160u || t.refresh_mhz < 23000u ||
        t.refresh_mhz > 240000u) {
        return;
    }
    if (t.pclk_hz > 600000000u) return; /* BCM2712 HDMI 2.0 max pixel clock = 600 MHz */
    for (uint32_t i = 0; i < out.timing_count; ++i) {
        auto &e = out.timings[i];
        const uint32_t diff = (e.refresh_mhz > t.refresh_mhz) ? (e.refresh_mhz - t.refresh_mhz)
                                                              : (t.refresh_mhz - e.refresh_mhz);
        if (e.width == t.width && e.height == t.height && diff < 300u) {
            if ((t.flags & kEdidFlagHasDtd) && !(e.flags & kEdidFlagHasDtd)) {
                const bool keep_pref = e.preferred || t.preferred;
                const uint8_t keep_vic = t.vic ? t.vic : e.vic;
                e = t;
                e.preferred = keep_pref;
                e.vic = keep_vic;
                if (keep_pref) e.flags |= kEdidFlagPreferred;
            } else {
                if (t.vic && !e.vic) e.vic = t.vic;
                if (t.preferred && !e.preferred) {
                    e.refresh_mhz = t.refresh_mhz;
                    e.preferred = true;
                    e.flags |= kEdidFlagPreferred;
                }
            }
            return;
        }
    }
    if (out.timing_count >= kEdidMaxTimings) return;
    out.timings[out.timing_count++] = t;
}

void fill_cvt_rb(uint32_t w, uint32_t h, uint32_t hz, EdidTiming &t) noexcept {
    t = {};
    if (hz < 24u) hz = 60u;
    const uint32_t h_fp = 48u;
    const uint32_t h_sw = 32u;
    const uint32_t h_bp = 80u;
    const uint32_t h_blank = h_fp + h_sw + h_bp; /* 160 px (VESA CVT-RB standard) */
    const uint32_t h_total = w + h_blank;
    const uint32_t v_fp = 3u;
    uint32_t v_sw = 5u;
    if (w * 3u == h * 4u)
        v_sw = 4u;
    else if (w * 10u == h * 16u)
        v_sw = 6u;
    else if (w * 9u != h * 16u)
        v_sw = 10u;
    /* VESA CVT-RB minimum vertical blanking = 460 us:
     * h_period_est_ns = (1e9 / hz - 460000) / h; v_blank = ceil(460000 / h_period_est_ns). */
    const uint64_t frame_ns = 1000000000ULL / hz;
    const uint64_t active_ns = (frame_ns > 460000ULL) ? (frame_ns - 460000ULL) : (frame_ns / 2ULL);
    uint32_t v_blank = static_cast<uint32_t>((460000ULL * h + active_ns - 1ULL) / active_ns);
    if (v_blank < v_fp + v_sw + 6u) v_blank = v_fp + v_sw + 6u;
    const uint32_t v_total = h + v_blank;
    const uint64_t raw_pclk = static_cast<uint64_t>(h_total) * v_total * hz;
    const uint32_t pclk_hz = static_cast<uint32_t>((raw_pclk / 250000ULL) * 250000ULL);
    const uint64_t total_px = static_cast<uint64_t>(h_total) * v_total;
    t.width = static_cast<uint16_t>(w);
    t.height = static_cast<uint16_t>(h);
    t.h_blank = static_cast<uint16_t>(h_blank);
    t.h_fp = static_cast<uint16_t>(h_fp);
    t.h_sw = static_cast<uint16_t>(h_sw);
    t.v_blank = static_cast<uint16_t>(v_blank);
    t.v_fp = static_cast<uint16_t>(v_fp);
    t.v_sw = static_cast<uint16_t>(v_sw);
    t.pclk_hz = pclk_hz;
    t.refresh_mhz = (total_px > 0ULL)
                        ? static_cast<uint32_t>((static_cast<uint64_t>(pclk_hz) * 1000ULL) / total_px)
                        : (hz * 1000u);
    t.flags = kEdidFlagHasDtd | kEdidFlagHPos; /* CVT-RB: +HSync, -VSync */
}

void edid_add_timing(EdidMode &out, uint32_t w, uint32_t h, uint32_t refresh_mhz, bool preferred) noexcept {
    EdidTiming t;
    const uint32_t hz = (refresh_mhz + 500u) / 1000u;
    fill_cvt_rb(w, h, hz ? hz : 60u, t);
    t.refresh_mhz = refresh_mhz;
    t.preferred = preferred;
    if (preferred) t.flags |= kEdidFlagPreferred;
    edid_add_timing_full(out, t);
}

bool parse_edid_dtd(const uint8_t dtd[18], EdidTiming &out, bool &interlaced, uint32_t *out_h_mm = nullptr,
                    uint32_t *out_v_mm = nullptr) noexcept {
    const uint32_t pclk_10khz = static_cast<uint32_t>(dtd[0]) | (static_cast<uint32_t>(dtd[1]) << 8);
    if (pclk_10khz == 0u) return false;
    const uint32_t h_active = static_cast<uint32_t>(dtd[2]) | ((static_cast<uint32_t>(dtd[4]) & 0xF0u) << 4);
    const uint32_t h_blank = static_cast<uint32_t>(dtd[3]) | ((static_cast<uint32_t>(dtd[4]) & 0x0Fu) << 8);
    const uint32_t v_active = static_cast<uint32_t>(dtd[5]) | ((static_cast<uint32_t>(dtd[7]) & 0xF0u) << 4);
    const uint32_t v_blank = static_cast<uint32_t>(dtd[6]) | ((static_cast<uint32_t>(dtd[7]) & 0x0Fu) << 8);
    if (h_active == 0u || v_active == 0u) return false;
    const uint32_t h_fp = static_cast<uint32_t>(dtd[8]) | ((static_cast<uint32_t>(dtd[11]) & 0xC0u) << 2);
    const uint32_t h_sw = static_cast<uint32_t>(dtd[9]) | ((static_cast<uint32_t>(dtd[11]) & 0x30u) << 4);
    const uint32_t v_fp =
        ((static_cast<uint32_t>(dtd[10]) >> 4) & 0x0Fu) | ((static_cast<uint32_t>(dtd[11]) & 0x0Cu) << 2);
    const uint32_t v_sw =
        (static_cast<uint32_t>(dtd[10]) & 0x0Fu) | ((static_cast<uint32_t>(dtd[11]) & 0x03u) << 4);
    if (out_h_mm)
        *out_h_mm = static_cast<uint32_t>(dtd[12]) | ((static_cast<uint32_t>(dtd[14]) & 0xF0u) << 4);
    if (out_v_mm)
        *out_v_mm = static_cast<uint32_t>(dtd[13]) | ((static_cast<uint32_t>(dtd[14]) & 0x0Fu) << 8);
    const uint64_t total_px =
        static_cast<uint64_t>(h_active + h_blank) * static_cast<uint64_t>(v_active + v_blank);
    interlaced = (dtd[17] & 0x80u) != 0u;
    out = {};
    out.width = static_cast<uint16_t>(h_active);
    out.height = static_cast<uint16_t>(v_active);
    out.refresh_mhz =
        (total_px > 0ULL)
            ? static_cast<uint32_t>((static_cast<uint64_t>(pclk_10khz) * 10000000ULL) / total_px)
            : 60000u;
    out.h_blank = static_cast<uint16_t>(h_blank);
    out.h_fp = static_cast<uint16_t>(h_fp);
    out.h_sw = static_cast<uint16_t>(h_sw);
    out.v_blank = static_cast<uint16_t>(v_blank);
    out.v_fp = static_cast<uint16_t>(v_fp);
    out.v_sw = static_cast<uint16_t>(v_sw);
    out.pclk_hz = pclk_10khz * 10000u;
    out.flags = kEdidFlagHasDtd;
    if ((dtd[17] & 0x18u) == 0x18u) {
        if (dtd[17] & 0x02u) out.flags |= kEdidFlagHPos;
        if (dtd[17] & 0x04u) out.flags |= kEdidFlagVPos;
    } else {
        out.flags |= kEdidFlagHPos;
    }
    return true;
}

[[gnu::cold, clang::minsize]] void edid_add_cea_vic(EdidMode &out, uint8_t vic) noexcept {
    /* Exact CEA-861-G progressive video timings (sync polarity +H/+V except VIC 1..3 -H/-V). */
    static constexpr struct {
        uint8_t vic;
        uint16_t w, h, h_fp, h_sw, h_bp, v_fp, v_sw, v_bp;
        uint32_t pclk_khz;
        uint8_t flags;
    } kVic[] = {
        {1u, 640u, 480u, 16u, 96u, 48u, 10u, 2u, 33u, 25175u, kEdidFlagHasDtd},
        {2u, 720u, 480u, 16u, 62u, 60u, 9u, 6u, 30u, 27000u, kEdidFlagHasDtd},
        {3u, 720u, 480u, 16u, 62u, 60u, 9u, 6u, 30u, 27000u, kEdidFlagHasDtd},
        {4u, 1280u, 720u, 110u, 40u, 220u, 5u, 5u, 20u, 74250u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {16u, 1920u, 1080u, 88u, 44u, 148u, 4u, 5u, 36u, 148500u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {17u, 720u, 576u, 12u, 64u, 68u, 5u, 5u, 39u, 27000u, kEdidFlagHasDtd},
        {18u, 720u, 576u, 12u, 64u, 68u, 5u, 5u, 39u, 27000u, kEdidFlagHasDtd},
        {19u, 1280u, 720u, 440u, 40u, 220u, 5u, 5u, 20u, 74250u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {31u, 1920u, 1080u, 528u, 44u, 148u, 4u, 5u, 36u, 148500u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {32u, 1920u, 1080u, 638u, 44u, 148u, 4u, 5u, 36u, 74250u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {33u, 1920u, 1080u, 528u, 44u, 148u, 4u, 5u, 36u, 74250u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {34u, 1920u, 1080u, 88u, 44u, 148u, 4u, 5u, 36u, 74250u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {41u, 1280u, 720u, 440u, 40u, 220u, 5u, 5u, 20u, 148500u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {47u, 1280u, 720u, 110u, 40u, 220u, 5u, 5u, 20u, 148500u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {63u, 1920u, 1080u, 88u, 44u, 148u, 4u, 5u, 36u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {64u, 1920u, 1080u, 528u, 44u, 148u, 4u, 5u, 36u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {89u, 2560u, 1080u, 548u, 44u, 148u, 4u, 5u, 36u, 185625u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {90u, 2560u, 1080u, 248u, 44u, 148u, 4u, 5u, 11u, 198000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {91u, 2560u, 1080u, 218u, 44u, 148u, 4u, 5u, 161u, 371250u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {92u, 2560u, 1080u, 548u, 44u, 148u, 4u, 5u, 161u, 495000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {93u, 3840u, 2160u, 1276u, 88u, 296u, 8u, 10u, 72u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {94u, 3840u, 2160u, 1056u, 88u, 296u, 8u, 10u, 72u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {95u, 3840u, 2160u, 176u, 88u, 296u, 8u, 10u, 72u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {96u, 3840u, 2160u, 1056u, 88u, 296u, 8u, 10u, 72u, 594000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {97u, 3840u, 2160u, 176u, 88u, 296u, 8u, 10u, 72u, 594000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {98u, 4096u, 2160u, 1020u, 88u, 296u, 8u, 10u, 72u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {99u, 4096u, 2160u, 968u, 88u, 128u, 8u, 10u, 72u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {100u, 4096u, 2160u, 88u, 88u, 128u, 8u, 10u, 72u, 297000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {101u, 4096u, 2160u, 968u, 88u, 128u, 8u, 10u, 72u, 594000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
        {102u, 4096u, 2160u, 88u, 88u, 128u, 8u, 10u, 72u, 594000u,
         kEdidFlagHasDtd | kEdidFlagHPos | kEdidFlagVPos},
    };
    for (const auto &v : kVic) {
        if (v.vic == vic) {
            EdidTiming t;
            t = {};
            t.width = v.w;
            t.height = v.h;
            t.h_fp = v.h_fp;
            t.h_sw = v.h_sw;
            t.h_blank = static_cast<uint16_t>(v.h_fp + v.h_sw + v.h_bp);
            t.v_fp = v.v_fp;
            t.v_sw = v.v_sw;
            t.v_blank = static_cast<uint16_t>(v.v_fp + v.v_sw + v.v_bp);
            t.pclk_hz = v.pclk_khz * 1000u;
            const uint64_t total_px = static_cast<uint64_t>(v.w + t.h_blank) * (v.h + t.v_blank);
            t.refresh_mhz = static_cast<uint32_t>((static_cast<uint64_t>(t.pclk_hz) * 1000ULL) / total_px);
            t.flags = v.flags;
            t.vic = vic;
            edid_add_timing_full(out, t);
            return;
        }
    }
}

[[gnu::cold, clang::minsize]] void edid_parse_cea_block(const uint8_t blk[128], EdidMode &out) noexcept {
    if (blk[0] != 0x02u || !edid_block_checksum_ok(blk)) return;
    out.hdr.read(blk);
    const uint32_t dtd_off = blk[2];
    /* 1. CEA-861 Data Block Collection (bytes 4 .. dtd_off-1) */
    if (dtd_off > 4u && dtd_off <= 127u) {
        uint32_t pos = 4u;
        while (pos < dtd_off) {
            const uint8_t hdr = blk[pos++];
            const uint32_t tag = (hdr >> 5) & 7u;
            const uint32_t len = hdr & 0x1Fu;
            if (pos + len > dtd_off) break;
            if (tag == 2u) { /* Video Data Block (Short Video Descriptors) */
                for (uint32_t i = 0; i < len; ++i) {
                    const uint8_t svd = blk[pos + i];
                    /* CTA-861-F: only SVDs 129..192 carry the native bit (VICs 1..64). 1..127 and
                     * 193..253 are VICs as they stand; 0, 128, 254 and 255 are reserved. */
                    const uint8_t vic = (svd >= 129u && svd <= 192u) ? (svd & 0x7Fu) : svd;
                    edid_add_cea_vic(out, vic);
                }
            } else if (tag == 3u && len >= 3u && blk[pos] == 0x03u && blk[pos + 1u] == 0x0Cu &&
                       blk[pos + 2u] == 0x00u) {
                /* HDMI 1.4b VSDB */
                out.is_hdmi = true;
                if (len >= 7u && blk[pos + 6u] > 0u) {
                    const uint16_t mhz = static_cast<uint16_t>(blk[pos + 6u]) * 5u;
                    if (mhz > out.max_tmds_mhz) out.max_tmds_mhz = mhz;
                }
                if (len >= 8u && (blk[pos + 7u] & 0x20u) != 0u) {
                    uint32_t voff = 8u;
                    if (blk[pos + 7u] & 0x80u) voff += 2u; /* Latency fields */
                    if (blk[pos + 7u] & 0x40u) voff += 2u; /* Interlaced latency fields */
                    if (voff + 2u <= len) {
                        const uint32_t vic_len = (blk[pos + voff + 1u] >> 5) & 7u;
                        voff += 2u;
                        for (uint32_t i = 0; i < vic_len && (voff + i) < len; ++i) {
                            const uint8_t hvic = blk[pos + voff + i];
                            if (hvic == 1u)
                                edid_add_cea_vic(out, 95u);
                            else if (hvic == 2u)
                                edid_add_cea_vic(out, 94u);
                            else if (hvic == 3u)
                                edid_add_cea_vic(out, 93u);
                            else if (hvic == 4u)
                                edid_add_cea_vic(out, 98u);
                        }
                    }
                }
            } else if (tag == 3u && len >= 7u && blk[pos] == 0xD8u && blk[pos + 1u] == 0x5Du &&
                       blk[pos + 2u] == 0xC4u) {
                /* HDMI Forum VSDB (HDMI 2.0 / 2.1): Max TMDS Char Rate + SCDC_Present */
                out.is_hdmi = true;
                if (blk[pos + 4u] > 0u) {
                    const uint16_t mhz = static_cast<uint16_t>(blk[pos + 4u]) * 5u;
                    if (mhz > out.max_tmds_mhz) out.max_tmds_mhz = mhz;
                }
                if (blk[pos + 5u] & 0x80u) out.scdc_supported = true;
            }
            pos += len;
        }
    }
    /* 2. CEA-861 Detailed Timing Descriptors */
    if (dtd_off >= 4u && dtd_off <= 109u) {
        for (uint32_t off = dtd_off; off + 18u <= 127u; off += 18u) {
            EdidTiming dt;
            dt = {};
            bool intl = false;
            if (parse_edid_dtd(blk + off, dt, intl) && !intl) {
                edid_add_timing_full(out, dt);
            }
        }
    }
}

/* The size of the panel, and its timings. edid_add_timing_full() drops what the port cannot send. */
[[gnu::cold, clang::minsize]] void edid_parse_display_id(const uint8_t blk[128], EdidMode &out) noexcept {
    if (!edid_block_checksum_ok(blk)) return;
    ::edid::NativeSize native{out.native_w, out.native_h};
    ::edid::read_display_id(blk, native, [&](const ::edid::ExtensionTiming &t) {
        if (t.preferred && !native.width) native = {t.width, t.height};
        if (t.clock_khz > 600000u) return; /* also keeps the clock in Hz below 32 bits */
        EdidTiming e{};
        e.width = t.width;
        e.height = t.height;
        e.h_blank = t.h_blank;
        e.h_fp = t.h_front;
        e.h_sw = t.h_sync;
        e.v_blank = t.v_blank;
        e.v_fp = t.v_front;
        e.v_sw = t.v_sync;
        e.pclk_hz = t.clock_khz * 1000u;
        e.refresh_mhz = static_cast<uint32_t>(
            uint64_t{e.pclk_hz} * 1000u /
            (uint64_t{uint32_t{t.width} + t.h_blank} * (uint32_t{t.height} + t.v_blank)));
        e.flags = static_cast<uint8_t>(kEdidFlagHasDtd | (t.h_positive ? kEdidFlagHPos : 0u) |
                                       (t.v_positive ? kEdidFlagVPos : 0u));
        edid_add_timing_full(out, e);
    });
    out.native_w = native.width;
    out.native_h = native.height;
}

bool aspect_consistent(uint32_t aw, uint32_t ah, uint32_t bw, uint32_t bh) noexcept {
    if (!aw || !ah || !bw || !bh) return false;
    const uint64_t lhs = static_cast<uint64_t>(aw) * bh;
    const uint64_t rhs = static_cast<uint64_t>(ah) * bw;
    const uint64_t diff = (lhs > rhs) ? (lhs - rhs) : (rhs - lhs);
    return diff * 100ULL <= rhs * 15ULL; /* within 15% */
}

} // namespace

void compute_cvt_rb_timing(uint32_t w, uint32_t h, uint32_t hz, EdidTiming &out) noexcept {
    fill_cvt_rb(w, h, hz, out);
}

bool parse_edid_full(const uint8_t *edid, uint32_t edid_len, EdidMode &out) noexcept {
    out = {};
    if (!edid || edid_len < 128u || !edid_block0_header_ok(edid)) return false;

    const uint16_t mfg = static_cast<uint16_t>((static_cast<uint16_t>(edid[8]) << 8) | edid[9]);
    out.manufacturer[0] = static_cast<char>(((mfg >> 10) & 0x1Fu) + '@');
    out.manufacturer[1] = static_cast<char>(((mfg >> 5) & 0x1Fu) + '@');
    out.manufacturer[2] = static_cast<char>((mfg & 0x1Fu) + '@');
    out.manufacturer[3] = 0;
    out.product_id =
        static_cast<uint16_t>(static_cast<uint16_t>(edid[10]) | (static_cast<uint16_t>(edid[11]) << 8));
    out.serial_number = static_cast<uint32_t>(edid[12]) | (static_cast<uint32_t>(edid[13]) << 8) |
                        (static_cast<uint32_t>(edid[14]) << 16) | (static_cast<uint32_t>(edid[15]) << 24);
    out.week_of_manufacture = edid[16];
    out.year_of_manufacture = static_cast<uint16_t>(1990u + edid[17]);
    out.width_cm = edid[21];
    out.height_cm = edid[22];
    out.features = edid[24];

    /* 10-bit CIE 1931 chromaticity (edid[25..34]) -> 16.16 fixed point (<< 6) */
    const uint32_t rg_lo = edid[25];
    const uint32_t bw_lo = edid[26];
    out.red_x = ((static_cast<uint32_t>(edid[27]) << 2) | ((rg_lo >> 6) & 3u)) << 6;
    out.red_y = ((static_cast<uint32_t>(edid[28]) << 2) | ((rg_lo >> 4) & 3u)) << 6;
    out.green_x = ((static_cast<uint32_t>(edid[29]) << 2) | ((rg_lo >> 2) & 3u)) << 6;
    out.green_y = ((static_cast<uint32_t>(edid[30]) << 2) | (rg_lo & 3u)) << 6;
    out.blue_x = ((static_cast<uint32_t>(edid[31]) << 2) | ((bw_lo >> 6) & 3u)) << 6;
    out.blue_y = ((static_cast<uint32_t>(edid[32]) << 2) | ((bw_lo >> 4) & 3u)) << 6;
    out.white_x = ((static_cast<uint32_t>(edid[33]) << 2) | ((bw_lo >> 2) & 3u)) << 6;
    out.white_y = ((static_cast<uint32_t>(edid[34]) << 2) | (bw_lo & 3u)) << 6;

    /* Parse all 4 Block-0 18-byte descriptor slots (DTDs, monitor name 0xFC, range limits 0xFD, serial number
     * as text 0xFF) */
    bool have_pref = false;
    uint32_t pref_h_mm = 0u, pref_v_mm = 0u;
    for (uint32_t slot = 0; slot < 4u; ++slot) {
        const uint8_t *d = edid + 54u + slot * 18u;
        if (d[0] == 0u && d[1] == 0u && d[2] == 0u && (d[3] == 0xFCu || d[3] == 0xFFu)) {
            char *text = d[3] == 0xFCu ? out.monitor_name : out.serial_text;
            if (!text[0]) {
                uint32_t n = 0u;
                for (; n < 13u; ++n) {
                    const uint8_t ch = d[5u + n];
                    if (ch == 0x0Au || ch == 0x00u) break;
                    text[n] = static_cast<char>(ch);
                }
                while (n > 0u && text[n - 1u] == ' ')
                    --n;
                text[n] = 0;
            }
            continue;
        }
        if (d[0] == 0u && d[1] == 0u && d[2] == 0u && d[3] == 0xFDu) {
            out.min_vrefresh = d[5];
            out.max_vrefresh = d[6];
            out.max_hfreq_khz = d[8];
            if (d[9] > 0u && d[9] != 0xFFu) out.max_pclk_mhz = static_cast<uint16_t>(d[9]) * 10u;
            continue;
        }
        EdidTiming dt;
        dt = {};
        bool intl = false;
        uint32_t hmm = 0u, vmm = 0u;
        if (parse_edid_dtd(d, dt, intl, &hmm, &vmm) && !intl) {
            if (!have_pref) {
                out.width = dt.width;
                out.height = dt.height;
                out.refresh_mhz = dt.refresh_mhz;
                out.interlaced = false;
                have_pref = true;
                pref_h_mm = hmm;
                pref_v_mm = vmm;
                dt.preferred = true;
                dt.flags |= kEdidFlagPreferred;
            }
            edid_add_timing_full(out, dt);
        }
    }

    /* Optional extensions: CEA-861 (Video Data Block VICs + HDMI 4K VSDB + HF-VSDB + DTDs) and DisplayID */
    for (uint32_t n = 1u; edid[126] && n < ::edid::max_blocks && (n + 1u) * 128u <= edid_len; ++n) {
        edid_parse_cea_block(edid + n * 128u, out);
        edid_parse_display_id(edid + n * 128u, out);
    }

    /* High-refresh CVT-RB synthesis for >60 Hz monitors (e.g. 120 Hz / 100 Hz / 75 Hz panels
     * advertising 48-120 Hz via Range Limits 0xFD + HDMI Forum VSDB within BCM2712's 600 MHz cap). */
    if (out.max_vrefresh >= 75u) {
        uint32_t link_max_mhz = out.scdc_supported ? 600u : 340u;
        if (out.max_tmds_mhz >= 150u && out.max_tmds_mhz < link_max_mhz) link_max_mhz = out.max_tmds_mhz;
        if (out.max_pclk_mhz >= 150u && out.max_pclk_mhz < link_max_mhz) link_max_mhz = out.max_pclk_mhz;
        const uint32_t max_pclk_hz = link_max_mhz * 1000000u;
        const uint32_t max_hfreq_hz =
            (out.max_hfreq_khz >= 60u) ? (static_cast<uint32_t>(out.max_hfreq_khz) * 1000u) : 255000u;
        static constexpr uint32_t kHighRates[] = {120u, 100u, 75u};
        const uint32_t base_count = out.timing_count;
        for (uint32_t i = 0; i < base_count && i < 8u; ++i) {
            const uint32_t w = out.timings[i].width;
            const uint32_t h = out.timings[i].height;
            if (w < 1280u || h < 720u) continue;
            for (uint32_t hz : kHighRates) {
                if (hz > out.max_vrefresh) continue;
                EdidTiming hi;
                fill_cvt_rb(w, h, hz, hi);
                const uint32_t h_total = hi.width + hi.h_blank;
                const uint32_t hfreq_hz = (h_total > 0u) ? (hi.pclk_hz / h_total) : 0u;
                if (hi.pclk_hz <= max_pclk_hz && hfreq_hz <= max_hfreq_hz) {
                    edid_add_timing_full(out, hi);
                }
            }
        }
    }

    /* Block-0 Standard Timing descriptors (8 entries at bytes 38..53) */
    for (uint32_t i = 0; i < 8u; ++i) {
        const uint8_t b0 = edid[38u + i * 2u];
        const uint8_t b1 = edid[39u + i * 2u];
        if ((b0 == 0x01u && b1 == 0x01u) || (b0 == 0x00u && b1 == 0x00u)) continue;
        const uint32_t w = (static_cast<uint32_t>(b0) + 31u) * 8u;
        const uint32_t ar = (b1 >> 6) & 3u;
        uint32_t h = 0u;
        if (ar == 0u)
            h = (w * 10u) / 16u;
        else if (ar == 1u)
            h = (w * 3u) / 4u;
        else if (ar == 2u)
            h = (w * 4u) / 5u;
        else
            h = (w * 9u) / 16u;
        const uint32_t hz = (static_cast<uint32_t>(b1 & 0x3Fu) + 60u) * 1000u;
        edid_add_timing(out, w, h, hz, false);
    }

    /* Block-0 Established Timings (common progressive VESA modes & refresh rates) */
    if (edid[36] & 0x01u) edid_add_timing(out, 1280u, 1024u, 75000u, false);
    if (edid[36] & 0x02u) edid_add_timing(out, 1024u, 768u, 75000u, false);
    if (edid[36] & 0x04u) edid_add_timing(out, 1024u, 768u, 70000u, false);
    if (edid[36] & 0x08u) edid_add_timing(out, 1024u, 768u, 60000u, false);
    if (edid[36] & 0x40u) edid_add_timing(out, 800u, 600u, 75000u, false);
    if (edid[36] & 0x80u) edid_add_timing(out, 800u, 600u, 72000u, false);
    if (edid[35] & 0x01u) edid_add_timing(out, 800u, 600u, 60000u, false);
    if (edid[35] & 0x04u) edid_add_timing(out, 640u, 480u, 75000u, false);
    if (edid[35] & 0x08u) edid_add_timing(out, 640u, 480u, 72000u, false);
    if (edid[35] & 0x20u) edid_add_timing(out, 640u, 480u, 60000u, false);

    if (!have_pref && out.timing_count > 0u) {
        out.width = out.timings[0].width;
        out.height = out.timings[0].height;
        out.refresh_mhz = out.timings[0].refresh_mhz;
        have_pref = true;
    }

    /* Sanity-check Block-0 physical size (cm) against native pixel aspect ratio.
     * Some HDMI capture bridges / cloned EDIDs (e.g. LT6911UXC) put 5:4 cm (47x39)
     * in bytes 21..22 while DTD #0 is 1920x1080 (597x336 mm, 16:9), which tricks
     * macOS SkyLight into picking 1280x1024 as native and hiding 16:9 HiDPI modes. */
    if (have_pref && !aspect_consistent(out.width_cm, out.height_cm, out.width, out.height)) {
        if (pref_h_mm >= 100u && pref_v_mm >= 100u &&
            aspect_consistent(pref_h_mm, pref_v_mm, out.width, out.height)) {
            out.width_cm = (pref_h_mm + 5u) / 10u;
            out.height_cm = (pref_v_mm + 5u) / 10u;
        } else {
            out.height_cm = 30u;
            out.width_cm = (30u * out.width + (out.height / 2u)) / out.height;
        }
    }

    out.valid = have_pref;
    return have_pref;
}

} // namespace malum::mbox
