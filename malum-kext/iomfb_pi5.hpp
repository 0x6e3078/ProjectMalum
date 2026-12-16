#pragma once
/* Raspberry Pi 5 HDMI as a native macOS display: an IOMobileFramebufferLegacy subclass.
 *
 * Apple's IOMobileFramebufferLegacy implements the whole WindowServer protocol (IOMobileFramebufferUserClient,
 * swap queueing, notifications, power). A concrete display driver only supplies the hardware hooks, the way
 * Apple's own AppleParavirtDisplay does for virtual Macs: publish the display's attributes, take each queued
 * swap, put its surfaces on screen, and report completion. This file is that driver for the VideoCore HDMI
 * scanout buffer: layer 0 (WindowServer's composited frame) is copied to the scanout buffer and layer 1 (the
 * hardware cursor plane) is blended on top, once per HDMI vertical sync. */

#include <stdint.h>

namespace ravyn {
struct IOService;
struct IOLock;
} // namespace ravyn

namespace ravyn::display::iomfb {

struct Scanout {
    uint8_t *pixels; /* kernel mapping of the HDMI scanout buffer (BGRA8888, alpha ignored) */
    uint32_t width;
    uint32_t height;
    uint32_t stride;      /* bytes per row */
    uint32_t frame_bytes; /* stride * height */
    bool double_buffered; /* a second frame follows the first; flip() selects which one scans out */
    void (*flip)(uint32_t index) noexcept;
    IOLock *lock;         /* serialises scanout writes with the rest of the display code */
    uint32_t refresh_mhz; /* vertical refresh in millihertz (60000 for 60 Hz) */
    uint32_t width_cm, height_cm;
    const char *manufacturer; /* EDID PNP id, e.g. "SHP" */
    const char *product_name; /* EDID monitor name, may be empty */
    const uint8_t *edid;      /* 128-byte EDID base block, or null */
    bool hidpi_modes;         /* malum_hidpi=1: publish multi-mode TimingElements & 2x HiDPI scaling */
    bool connected_at_boot;   /* false when malum_hotplug=1 and headless at boot */
    bool virtual_display;     /* true for virtual 1080p RAM desktop (clock-paced vsync) */
};

/* Create and attach the framebuffer service under `provider`, then start it on its own thread (start waits for
 * IOSurfaceRoot). Returns the service, or null if it could not be created. */
IOService *start(IOService *provider, const Scanout &scanout) noexcept;

/* Hot-plug support: switch active scanout buffer/EDID, republish DisplayAttributes/TimingElements,
 * and notify WindowServer via IOMobileFramebufferLegacy::hotPlug_notify. */
void reconfigure(const Scanout &scanout, bool connected) noexcept;
void set_connected(bool connected) noexcept;

} // namespace ravyn::display::iomfb
