#pragma once
#include <stdint.h>

// HDMI timing and firmware contracts from pectin b428f5c (platform/bcm2712/vc_mailbox.hpp).
namespace ravyn::mbox {
inline constexpr uint32_t kClkM2mc = 13u;     /* HDMI HSM clock */
inline constexpr uint32_t kClkPixelBvb = 14u; /* HDMI Pixel BVB clock */
inline constexpr uint32_t kClkDisp = 16u;     /* HVS DISP clock */

inline constexpr uint32_t kEdidMaxTimings = 32u;
inline constexpr uint8_t kEdidFlagPreferred = 1u << 0;
inline constexpr uint8_t kEdidFlagHasDtd = 1u << 1;
inline constexpr uint8_t kEdidFlagHPos = 1u << 2;
inline constexpr uint8_t kEdidFlagVPos = 1u << 3;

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
};

struct EdidMode {
    bool valid;
    char manufacturer[4];
    char monitor_name[14];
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
} // namespace ravyn::mbox
