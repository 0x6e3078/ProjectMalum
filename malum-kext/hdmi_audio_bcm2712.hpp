#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include <stddef.h>
#include <stdint.h>

namespace ravyn::hdmi_audio {

bool enabled() noexcept;
void capture_boot_sink(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version,
                       const char *monitor) noexcept;
const char *controller_compatible() noexcept;
const char *sink_name() noexcept;
uint8_t sink_rates() noexcept;
void invalidate_link() noexcept;
void reconnect_sink(uint32_t port, const uint8_t *edid, size_t length) noexcept;
bool register_device() noexcept;

bool prepare() noexcept;
bool start(uint32_t rate_hz) noexcept;
bool stop() noexcept;
bool link_ok() noexcept;
bool link_clock_unchanged() noexcept;
bool dma_frame(uint32_t &frame) noexcept;
void log_transport_state(bool hdmi_active) noexcept;
void write_frame(uint32_t frame, int16_t left, int16_t right) noexcept;
void write_barrier() noexcept;

} // namespace ravyn::hdmi_audio
