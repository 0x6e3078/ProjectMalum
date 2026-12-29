#pragma once
#include <stdint.h>
#include "display_hdr.hpp"
#include "edid_extension.hpp"

// HDMI timing and firmware contracts from pectin b428f5c (platform/bcm2712/vc_mailbox.hpp).
namespace malum::mbox {
inline constexpr uint32_t kClkM2mc = 13u;     /* HDMI HSM clock */
inline constexpr uint32_t kClkPixelBvb = 14u; /* HDMI Pixel BVB clock */
inline constexpr uint32_t kClkDisp = 16u;     /* HVS DISP clock */

inline constexpr uint32_t kEdidMaxTimings = 32u;
inline constexpr uint32_t kEdidMaxBytes = ::edid::max_blocks * ::edid::block_size;
inline constexpr uint8_t kEdidFlagPreferred = 1u << 0;
inline constexpr uint8_t kEdidFlagHasDtd = 1u << 1;
inline constexpr uint8_t kEdidFlagHPos = 1u << 2;
inline constexpr uint8_t kEdidFlagVPos = 1u << 3;
inline constexpr uint8_t kEdidFeatureSrgb = 1u << 2; /* sRGB is the default colour space */

struct EdidTiming {
    uint16_t width;
    uint16_t height;
    uint32_t refresh_mhz;
    uint16_t h_blank;
    uint16_t h_fp;
    uint16_t h_sw;
    uint16_t v_blank;
    uint16_t v_fp;
    uint16_t v_sw;
    uint32_t pclk_hz;
    uint8_t flags;
    uint8_t vic;
    bool preferred;
    uint8_t hdr_peak = 0u; /* EDID peak luminance code for HDR10, 0 for SDR */
    bool ten_bits = false; /* 10 bits per color on the cable instead of 8: 5/4 of the characters */
    constexpr uint32_t link_hz() const noexcept {
        return ten_bits ? static_cast<uint32_t>(static_cast<uint64_t>(pclk_hz) * 5u / 4u) : pclk_hz;
    }
};

struct EdidMode {
    bool valid;
    char manufacturer[4];
    char monitor_name[14];
    char serial_text[14];
    uint8_t features;            /* byte 24: power states and default colour space */
    uint16_t native_w, native_h; /* the panel from DisplayID, else 0; no mode may have that size */
    uint16_t product_id;
    uint32_t serial_number;
    uint8_t week_of_manufacture;
    uint16_t year_of_manufacture;
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t width_cm;
    uint32_t height_cm;
    bool interlaced;
    uint8_t min_vrefresh;
    uint8_t max_vrefresh;
    uint16_t max_hfreq_khz;
    uint16_t max_pclk_mhz;
    uint16_t max_tmds_mhz;
    bool is_hdmi;
    bool scdc_supported;
    display::hdr::Sink hdr{};
    /* 16.16 fixed-point CIE 1931 chromaticity coordinates (0..65535) */
    uint32_t red_x, red_y;
    uint32_t green_x, green_y;
    uint32_t blue_x, blue_y;
    uint32_t white_x, white_y;
    uint32_t timing_count;
    EdidTiming timings[kEdidMaxTimings];
};

struct DisplaySettings {
    uint32_t width, height, depth, pitch, virtual_width, virtual_height;
};
bool query_display_count(uint32_t &count) noexcept;
bool get_display_settings(uint32_t index, DisplaySettings &settings) noexcept;

/* What macOS knows a display by. WindowServer hashes vendor, product, serial, year and week into the key under
 * which it keeps the display's settings (underscan, resolution, arrangement). If one of them changes, macOS sees
 * another display and its settings are gone, so they come from the EDID alone and never from the mode, the port or
 * a boot argument. See docs/OVERSCAN.md. */
struct ProductIdentity {
    const char *maker;
    uint32_t vendor; /* 0: not published */
    uint32_t product, serial, week, year;
};

/* edid: the raw block 0 that m was read from, or null without a display's EDID. */
inline ProductIdentity product_identity(const EdidMode *m, const uint8_t *edid) noexcept {
    if (!m || !edid) return {"RPI", 0u, 0x2712u, 1u, 1u, 2025u};
    return {m->manufacturer[0] ? m->manufacturer : "RPI",
            (static_cast<uint32_t>(edid[8]) << 8) | edid[9],
            m->product_id ? m->product_id : 0x2712u,
            m->serial_number ? m->serial_number : 1u,
            m->week_of_manufacture,
            m->year_of_manufacture >= 1990u ? m->year_of_manufacture : 2025u};
}

/* The primaries and the white point are all there and can be right. */
inline bool edid_colors_ok(const EdidMode &m) noexcept {
    return m.red_x > m.green_x && m.green_y > m.blue_y && m.green_x && m.red_y && m.blue_x && m.blue_y &&
           m.white_x && m.white_y;
}

/* What macOS is told about the colours: x and y (16.16) of red, green, blue and white. Display P3 with HDR: apps
 * play HDR only on a display with that many colours, and mfws_hdr10_colors() converts from them. Otherwise sRGB,
 * unless the display's own are wanted, and it reports some that can be right. */
struct PublishedColors {
    uint32_t xy[8];
    bool srgb; /* the default colour space */
};
inline PublishedColors published_colors(const EdidMode *m, bool own, bool hdr) noexcept {
    if (hdr) return {{44564u, 20972u, 17367u, 45220u, 9830u, 3932u, 20493u, 21561u}, false};
    if (!own || !m || !edid_colors_ok(*m))
        return {{41943u, 21627u, 19661u, 39322u, 9830u, 3932u, 20493u, 21561u}, true};
    return {{m->red_x, m->red_y, m->green_x, m->green_y, m->blue_x, m->blue_y, m->white_x, m->white_y},
            (m->features & kEdidFeatureSrgb) != 0u};
}

/* A 128-byte EDID block adds up to 0. */
inline bool edid_sum_ok(const uint8_t *b) noexcept {
    uint8_t sum = 0u;
    for (uint32_t i = 0; i < 128u; ++i)
        sum = static_cast<uint8_t>(sum + b[i]);
    return sum == 0u;
}

/* Block 0: the fixed header, and the sum. */
inline bool edid_header_ok(const uint8_t *b) noexcept {
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (uint32_t i = 0; i < 8u; ++i)
        if (b[i] != kHeader[i]) return false;
    return edid_sum_ok(b);
}

/* Write one HDMI 2.0 SCDC register (7-bit I2C slave 0x54) on HDMI port 0/1 DDC bus. */
bool scdc_write(uint32_t port, uint8_t reg, uint8_t val) noexcept;
/* Synthesize a VESA CVT Reduced Blanking timing for (w, h, hz). */
void compute_cvt_rb_timing(uint32_t w, uint32_t h, uint32_t hz, EdidTiming &out) noexcept;

/* Words the firmware returned for the last alloc_framebuffer() property message. */
struct FbAllocDiag {
    uint32_t req_w, req_h, double_buffer, call_ok;
    uint32_t msg_code;                /* 0x80000000 = processed */
    uint32_t phys_rc, phys_w, phys_h; /* set physical WH tag: response code, width, height */
    uint32_t alloc_rc, alloc_base, alloc_size, pitch;
};
const FbAllocDiag &last_fb_alloc_diag() noexcept;
bool parse_edid_full(const uint8_t *edid, uint32_t edid_len, EdidMode &out) noexcept;

bool blank_screen_on_display(uint32_t index, bool blank) noexcept;
uint32_t restore_v3d_clock() noexcept;
} // namespace malum::mbox
