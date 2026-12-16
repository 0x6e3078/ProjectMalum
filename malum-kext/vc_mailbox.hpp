#pragma once
/* Clean-room BCM2712 VideoCore Property Mailbox driver (clocks, thermal, board info). */

#include <stdint.h>

namespace ravyn::fan {
/* Pi 5 fan header: RP1 PWM1 channel 3 on GPIO45 (needs RP1 BAR1, i.e. after Ethernet). Picks the
 * mode from the malum_fan= boot-arg (frosty|quiet|pios|max), else frosty when overclocked, else pios. */
bool init() noexcept;
struct Sample {
    bool ready;
    uint32_t duty, rpm;
    bool stalled;
};
struct Telemetry {
    uint32_t temp_millic;
    uint32_t duty;
    uint32_t tach_rpm;
    uint32_t requested_rpm;
    bool active;
    bool automatic;
    bool measured;
    bool controllable;
    bool manual;
};
/* Called by the thermal watchdog every fanctl::kPollMs; temp_ok is false when the read failed. */
Sample update(bool temp_ok, uint32_t temp_millic, uint32_t now_ms, bool throttled) noexcept;
void query_telemetry(Telemetry &out) noexcept;
} // namespace ravyn::fan

namespace ravyn::mbox {

/* Clock IDs defined by Raspberry Pi firmware Property Mailbox protocol */
inline constexpr uint32_t kClkArm = 3u;
inline constexpr uint32_t kClkCore = 4u;
inline constexpr uint32_t kClkV3d = 5u;
inline constexpr uint32_t kClkEmmc2 = 12u;

/* Raspberry Pi 5 DA9091 PMIC RTC register IDs (drivers/rtc/rtc-rpi.c) */
inline constexpr uint32_t kRtcRegTime = 0u;
inline constexpr uint32_t kRtcRegAlarm = 1u;
inline constexpr uint32_t kRtcRegAlarmPending = 2u;
inline constexpr uint32_t kRtcRegAlarmEnable = 3u;
inline constexpr uint32_t kRtcRegBbatChgVolts = 4u;
inline constexpr uint32_t kRtcRegBbatChgVoltsMin = 5u;
inline constexpr uint32_t kRtcRegBbatChgVoltsMax = 6u;
inline constexpr uint32_t kRtcRegBbatVolts = 7u;

struct Telemetry {
    uint32_t board_rev;
    uint32_t arm_cur_hz;
    uint32_t arm_meas_hz;
    uint32_t arm_max_hz;
    uint32_t v3d_cur_hz;
    uint32_t v3d_meas_hz;
    uint32_t v3d_max_hz;
    uint32_t temp_millic;
    uint32_t throttled;
};

struct FramebufferInfo {
    uint64_t phys_addr;
    uint32_t size;
    uint32_t width;
    uint32_t height;
    uint32_t virtual_height;
    uint32_t pitch;
    uint32_t depth;
};

struct EdidMode {
    bool valid;
    char manufacturer[4];
    char monitor_name[14];
    uint32_t width;
    uint32_t height;
    uint32_t refresh_mhz;
    uint32_t width_cm;
    uint32_t height_cm;
    bool interlaced;
};

bool init() noexcept;
bool is_ready() noexcept;
uint32_t board_revision() noexcept;
bool firmware_revision(uint32_t &out) noexcept;
bool alloc_framebuffer(uint32_t width, uint32_t height, uint32_t depth, FramebufferInfo &out,
                       bool double_buffer = true) noexcept;
bool set_virtual_offset(uint32_t x, uint32_t y) noexcept;
bool wait_vsync() noexcept;
bool blank_screen(bool blank) noexcept;
uint32_t get_num_displays() noexcept;
bool get_display_id(uint32_t index, uint32_t &id) noexcept;
bool get_physical_wh(uint32_t *out_w, uint32_t *out_h) noexcept;
bool set_display_num(uint32_t display_id) noexcept;
bool get_edid_block(uint32_t block_num, uint8_t out_block[128]) noexcept;
/* Firmware display id the EDID came from via the per-display tag, or 0xffffffff (legacy tag / none). */
uint32_t edid_display_id() noexcept;
bool parse_edid_preferred_mode(const uint8_t edid[128], EdidMode &out) noexcept;

/* BCM2712 HDMI DDC (Broadcom STB BSC I2C at 0x107d508200 / 0x107d508280) presence & EDID reads.
 * Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */
enum class DdcProbe : uint8_t { kNoAnswer, kEdid, kNotEdid, kUnavailable };
DdcProbe probe_ddc(uint32_t port, uint8_t out_head[32], uint32_t *out_st = nullptr) noexcept;
bool read_ddc_edid(uint8_t out_edid[256], uint32_t *out_len, uint32_t *out_port = nullptr,
                   uint32_t *out_attempts = nullptr) noexcept;
bool read_ddc_edid_on_port(uint32_t port, uint8_t out_edid[256], uint32_t *out_len,
                           uint32_t *out_attempts = nullptr) noexcept;

bool set_clock_state(uint32_t clk_id, uint32_t state) noexcept;
bool set_clock_rate(uint32_t clk_id, uint32_t rate_hz, uint32_t skip_turbo,
                    uint32_t *actual_hz = nullptr) noexcept;
bool get_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept;
bool get_max_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept;
bool get_min_clock_rate(uint32_t clk_id, uint32_t *out_hz) noexcept;
bool get_clock_measured(uint32_t clk_id, uint32_t *out_hz) noexcept;
bool get_temperature(uint32_t *out_millic) noexcept;
bool latest_temperature_millic(uint32_t *out_millic) noexcept;
bool latest_pmic(uint64_t *out_uv, uint64_t *out_ua) noexcept;
bool get_rtc_reg(uint32_t reg_id, uint32_t *out_val) noexcept;
bool set_rtc_reg(uint32_t reg_id, uint32_t val) noexcept;
/* GET_BOARD_MAC_ADDRESS (0x00010003): the board's base (Ethernet) MAC from OTP. */
bool get_board_mac(uint8_t out_mac[6]) noexcept;
bool get_board_serial(char (&out)[17]) noexcept;
/* GET_GENCMD_RESULT (0x00030080): run a VideoCore vcgencmd command over the property channel. */
bool gencmd(const char *cmd, char *out, uint32_t out_len, uint32_t *out_status = nullptr) noexcept;

uint32_t v3d_target_hz() noexcept;
uint32_t arm_target_hz() noexcept;
void query_telemetry(Telemetry &out) noexcept;
void set_target_clocks(uint32_t arm_mhz, uint32_t v3d_mhz, uint32_t *actual_arm_mhz,
                       uint32_t *actual_v3d_mhz) noexcept;

/* Cortex-A76 idle <-> boost governor (cpu_dvfs_governor.hpp). Default OFF;
 * enabled via boot-arg malum_dvfs=1. */
struct CpuDvfsStatus {
    bool governed;
    uint32_t cur_hz;
    uint32_t min_hz;
    uint32_t max_hz;
    uint32_t ceiling_hz;
    uint64_t transitions;
};
void cpu_dvfs_start() noexcept;
void cpu_dvfs_status(CpuDvfsStatus &out) noexcept;

} // namespace ravyn::mbox
