#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * Pure freestanding EDID multi-timing extraction, DisplayAttributes/TimingElements mode
 * table builder, and 80-byte IOAVVideoTimingData generator. Zero kernel calls, host-testable.
 */

#include <stdint.h>

namespace malum::display::modes {

inline constexpr uint32_t kMaxModes = 16u;
inline constexpr uint32_t kTimingIdBase = 1000u;
inline constexpr uint32_t kColorIdBase = 100u;

struct TimingEntry {
    uint32_t timing_id;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t h_blank;
    uint32_t h_fp;
    uint32_t h_sw;
    uint32_t v_blank;
    uint32_t v_fp;
    uint32_t v_sw;
    uint32_t pclk_hz;
    bool h_positive;
    bool v_positive;
    bool has_dtd;
    bool preferred;
};

/* IOAVVideoTimingData: 4-byte header, horizontal & vertical axes, 3 tail words (pclk_hz at tail[0],
 * scan information at tail[2]). */
struct AvAxis {
    uint32_t total, active, sync_width, back_porch, front_porch;
    int32_t sync_rate;
    uint32_t sync_polarity, pixel_repetition;
};

struct AvTiming {
    uint32_t header;
    AvAxis h, v;
    uint32_t tail[3];
};
static_assert(sizeof(AvTiming) == 80u, "IOAVVideoTimingData layout");

/* IOAVVideoScanInformation. IOAVFamily publishes IsOverscanned only for Overscanned, and that
 * flag is what makes Displays settings offer the Underscan slider (docs/OVERSCAN.md). */
enum class ScanInformation : uint32_t { Unknown = 0, Overscanned = 1, Underscanned = 2, Selectable = 3 };

inline bool parse_dtd(const uint8_t d[18], TimingEntry &out) noexcept {
    if (!d) return false;
    const uint32_t pclk_10khz = static_cast<uint32_t>(d[0]) | (static_cast<uint32_t>(d[1]) << 8);
    if (pclk_10khz == 0u) return false;
    const bool interlaced = (d[17] & 0x80u) != 0u;
    if (interlaced) return false;
    const uint32_t h_active = static_cast<uint32_t>(d[2]) | ((static_cast<uint32_t>(d[4]) & 0xf0u) << 4);
    const uint32_t h_blank = static_cast<uint32_t>(d[3]) | ((static_cast<uint32_t>(d[4]) & 0x0fu) << 8);
    const uint32_t v_active = static_cast<uint32_t>(d[5]) | ((static_cast<uint32_t>(d[7]) & 0xf0u) << 4);
    const uint32_t v_blank = static_cast<uint32_t>(d[6]) | ((static_cast<uint32_t>(d[7]) & 0x0fu) << 8);
    if (h_active < 640u || h_active > 4096u || v_active < 480u || v_active > 2160u) return false;
    const uint32_t h_fp = static_cast<uint32_t>(d[8]) | ((static_cast<uint32_t>(d[11]) & 0xc0u) << 2);
    const uint32_t h_sw = static_cast<uint32_t>(d[9]) | ((static_cast<uint32_t>(d[11]) & 0x30u) << 4);
    const uint32_t v_fp = static_cast<uint32_t>(d[10] >> 4) | ((static_cast<uint32_t>(d[11]) & 0x0cu) << 2);
    const uint32_t v_sw =
        static_cast<uint32_t>(d[10] & 0x0fu) | ((static_cast<uint32_t>(d[11]) & 0x03u) << 4);
    if (h_fp + h_sw > h_blank || v_fp + v_sw > v_blank) return false;
    const uint64_t total_px =
        static_cast<uint64_t>(h_active + h_blank) * static_cast<uint64_t>(v_active + v_blank);
    if (total_px == 0ULL) return false;
    const uint32_t pclk_hz = pclk_10khz * 10000u;
    const uint32_t refresh_mhz = static_cast<uint32_t>((static_cast<uint64_t>(pclk_hz) * 1000ULL) / total_px);
    if (refresh_mhz < 23000u || refresh_mhz > 240000u) return false;

    out = TimingEntry{};
    out.width = h_active;
    out.height = v_active;
    out.refresh_mhz = refresh_mhz;
    out.h_blank = h_blank;
    out.h_fp = h_fp;
    out.h_sw = h_sw;
    out.v_blank = v_blank;
    out.v_fp = v_fp;
    out.v_sw = v_sw;
    out.pclk_hz = pclk_hz;
    out.h_positive = (d[17] & 0x02u) != 0u;
    out.v_positive = (d[17] & 0x04u) != 0u;
    out.has_dtd = true;
    return true;
}

struct ModeTable {
    TimingEntry entries[kMaxModes]{};
    uint32_t count = 0u;
    uint32_t timing_id_base = kTimingIdBase;

    void reset(uint32_t base_id = kTimingIdBase) noexcept {
        count = 0u;
        timing_id_base = base_id;
    }

    bool add(uint32_t w, uint32_t h, uint32_t refresh_mhz, bool preferred,
             const TimingEntry *dtd = nullptr) noexcept {
        if (w < 640u || w > 4096u || h < 480u || h > 2160u) return false;
        if (refresh_mhz < 23000u || refresh_mhz > 240000u) refresh_mhz = 60000u;
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t diff = (entries[i].refresh_mhz > refresh_mhz)
                                      ? (entries[i].refresh_mhz - refresh_mhz)
                                      : (refresh_mhz - entries[i].refresh_mhz);
            if (entries[i].width == w && entries[i].height == h && diff < 300u) return false;
        }
        if (count >= kMaxModes) return false;
        TimingEntry e{};
        e.timing_id = timing_id_base + count;
        e.width = w;
        e.height = h;
        e.refresh_mhz = refresh_mhz;
        e.preferred = preferred;
        if (dtd && dtd->has_dtd && dtd->width == w && dtd->height == h) {
            e.h_blank = dtd->h_blank;
            e.h_fp = dtd->h_fp;
            e.h_sw = dtd->h_sw;
            e.v_blank = dtd->v_blank;
            e.v_fp = dtd->v_fp;
            e.v_sw = dtd->v_sw;
            e.pclk_hz = dtd->pclk_hz;
            e.h_positive = dtd->h_positive;
            e.v_positive = dtd->v_positive;
            e.has_dtd = true;
        }
        entries[count++] = e;
        return true;
    }

    const TimingEntry *find_by_id(uint32_t timing_id) const noexcept {
        for (uint32_t i = 0u; i < count; ++i) {
            if (entries[i].timing_id == timing_id) return &entries[i];
        }
        return nullptr;
    }

    /* Build mode table from active framebuffer size + optional 128-byte EDID block 0.
     * Index 0 is always the active firmware/virtual framebuffer resolution (preferred=true).
     * When multi_mode is false, only the single active mode is published. */
    void build(uint32_t fb_w, uint32_t fb_h, uint32_t active_refresh_mhz, const uint8_t *edid128,
               bool multi_mode, uint32_t base_id = kTimingIdBase) noexcept {
        reset(base_id);
        TimingEntry dtds[4]{};
        uint32_t dtd_count = 0u;
        const TimingEntry *match_dtd = nullptr;
        uint32_t pref_hz =
            (active_refresh_mhz >= 23000u && active_refresh_mhz <= 240000u) ? active_refresh_mhz : 60000u;

        if (edid128) {
            for (uint32_t i = 0u; i < 4u; ++i) {
                TimingEntry t{};
                if (parse_dtd(edid128 + 54u + i * 18u, t)) {
                    dtds[dtd_count++] = t;
                    if (!match_dtd && t.width == fb_w && t.height == fb_h) {
                        match_dtd = &dtds[dtd_count - 1u];
                        pref_hz = t.refresh_mhz;
                    }
                }
            }
        }

        add(fb_w, fb_h, pref_hz, true, match_dtd);
        if (!multi_mode) return;

        if (edid128) {
            for (uint32_t i = 0u; i < dtd_count; ++i) {
                add(dtds[i].width, dtds[i].height, dtds[i].refresh_mhz, false, &dtds[i]);
            }
            /* EDID Standard Timings (bytes 38..53, 8 pairs). */
            for (uint32_t i = 0u; i < 8u; ++i) {
                const uint8_t b0 = edid128[38u + i * 2u];
                const uint8_t b1 = edid128[39u + i * 2u];
                if ((b0 == 0x01u && b1 == 0x01u) || (b0 == 0x00u && b1 == 0x00u)) continue;
                const uint32_t w = (static_cast<uint32_t>(b0) + 31u) * 8u;
                uint32_t h = 0u;
                switch ((b1 >> 6) & 3u) {
                case 0u:
                    h = (w * 10u) / 16u;
                    break;
                case 1u:
                    h = (w * 3u) / 4u;
                    break;
                case 2u:
                    h = (w * 4u) / 5u;
                    break;
                default:
                    h = (w * 9u) / 16u;
                    break;
                }
                const uint32_t hz = ((b1 & 0x3fu) + 60u) * 1000u;
                if (w <= fb_w && h <= fb_h) add(w, h, hz, false);
            }
            /* EDID Established Timings (bytes 35..36) for common desktop fallbacks. */
            if (edid128[35] & 0x01u) add(800u, 600u, 60000u, false);
            if (edid128[36] & 0x08u) add(1024u, 768u, 60000u, false);
            if (edid128[36] & 0x01u) add(1280u, 1024u, 75000u, false);
        }

        /* Standard 16:9 / 4:3 scaled/fallback modes within the active scanout dimensions. */
        static constexpr struct {
            uint32_t w, h;
        } kStdModes[] = {
            {1920u, 1080u},
            {1600u, 900u},
            {1280u, 720u},
            {1024u, 768u},
        };
        for (const auto &m : kStdModes) {
            if (m.w <= fb_w && m.h <= fb_h) add(m.w, m.h, 60000u, false);
        }
    }
};

inline void build_av_timing(const TimingEntry &m, AvTiming &td,
                            ScanInformation scan = ScanInformation::Unknown) noexcept {
    td = AvTiming{};
    const uint32_t refresh_mhz =
        (m.refresh_mhz >= 23000u && m.refresh_mhz <= 240000u) ? m.refresh_mhz : 60000u;
    const uint32_t refresh_16_16 =
        static_cast<uint32_t>((static_cast<uint64_t>(refresh_mhz) << 16) / 1000ULL);
    const bool has_dtd = m.has_dtd && m.h_blank > (m.h_fp + m.h_sw) && m.v_blank > (m.v_fp + m.v_sw);
    const uint32_t h_fp = has_dtd ? m.h_fp : 48u;
    const uint32_t h_sw = has_dtd ? m.h_sw : 32u;
    const uint32_t h_bp = has_dtd ? (m.h_blank - m.h_fp - m.h_sw) : 80u;
    const uint32_t v_fp = has_dtd ? m.v_fp : 3u;
    const uint32_t v_sw = has_dtd ? m.v_sw : 5u;
    const uint32_t v_bp = has_dtd ? (m.v_blank - m.v_fp - m.v_sw) : 23u;
    const uint32_t h_total = m.width + h_fp + h_sw + h_bp;
    const uint32_t v_total = m.height + v_fp + v_sw + v_bp;
    const uint32_t pclk_hz =
        (has_dtd && m.pclk_hz > 0u)
            ? m.pclk_hz
            : static_cast<uint32_t>((static_cast<uint64_t>(h_total) * v_total * refresh_mhz) / 1000ULL);

    td.header = 0u;
    td.h = AvAxis{h_total,
                  m.width,
                  h_sw,
                  h_bp,
                  h_fp,
                  static_cast<int32_t>((static_cast<uint64_t>(v_total) * refresh_16_16) / 1000ULL),
                  (!has_dtd || m.h_positive) ? 1u : 0u,
                  0u};
    td.v = AvAxis{v_total,
                  m.height,
                  v_sw,
                  v_bp,
                  v_fp,
                  static_cast<int32_t>(refresh_16_16),
                  (has_dtd && m.v_positive) ? 1u : 0u,
                  0u};
    td.tail[0] = pclk_hz;
    td.tail[2] = static_cast<uint32_t>(scan);
}

} // namespace malum::display::modes
