#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission. */

#include "wifi_native_scan_worker.hpp"

struct IO80211CommandGate;

namespace malum::wifi_native::native {

struct IO80211Controller;
struct IO80211SkywalkInterface;

struct WclKernelTarget {
    IO80211Controller *controller;
    IO80211SkywalkInterface *station;
    IO80211CommandGate *gate;
};

// The controller, station and Wi-Fi gate must outlive queued events.
void post_stock_scan_event(void *context, uint32_t type, ByteView payload) noexcept;

} // namespace malum::wifi_native::native
