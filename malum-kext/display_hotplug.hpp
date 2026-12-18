#pragma once
/* Ported from Pectin (github.com/Cosmo/pectin, 60541f9) by Cosmo; used with permission.
 *
 * HDMI monitor presence tracking and IOMobileFramebuffer hot-plug notification bookkeeping for the
 * Raspberry Pi 5 display driver (display_bcm2712.cpp / iomfb_pi5.cpp). Pure logic, no kernel calls,
 * so every decision is host-testable (tests/test_display.py).
 *
 * Presence: the display driver polls the HDMI DDC bus (I2C address 0x50) of both HDMI ports. A
 * monitor that is attached and powered answers with the EDID block-0 header. HPD is not used: the
 * HDMI_HOTPLUG level register sits in the HDMI core block, which is not clocked when the firmware
 * found no display at boot, and some HDMI receivers keep HPD high while their DDC is not answering.
 */

#include <stdint.h>

namespace ravyn::display::hotplug {

// GET_DISPLAY_ID returns the firmware output ID. Firmware display indices
// are compacted, so index zero can represent either HDMI connector.
constexpr int hdmi_port_for_display_id(uint32_t id) noexcept {
    switch (id) {
    case 2u:
        return 0;
    case 7u:
        return 1;
    default:
        return -1;
    }
}

/* --------------------------------------------------------------------------------------------
 * Monitor identity: HDMI port and EDID bytes 8..17 (manufacturer, product, serial, week, year).
 * ------------------------------------------------------------------------------------------ */
struct EdidId {
    uint8_t b[10];
    bool valid;
    uint8_t port;
};

inline bool edid_header_ok(const uint8_t *edid32) noexcept {
    if (!edid32) return false;
    static constexpr uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    for (uint32_t i = 0u; i < 8u; ++i) {
        if (edid32[i] != kHeader[i]) return false;
    }
    return true;
}

inline EdidId edid_id_from(const uint8_t *edid32, uint32_t port) noexcept {
    EdidId id{};
    if (!edid32 || !edid_header_ok(edid32)) return id;
    for (uint32_t i = 0u; i < 10u; ++i)
        id.b[i] = edid32[8u + i];
    id.valid = true;
    id.port = static_cast<uint8_t>(port);
    return id;
}

inline bool same_id(const EdidId &a, const EdidId &b) noexcept {
    if (a.valid != b.valid) return false;
    if (!a.valid) return true;
    if (a.port != b.port) return false;
    for (uint32_t i = 0u; i < 10u; ++i) {
        if (a.b[i] != b.b[i]) return false;
    }
    return true;
}

/* --------------------------------------------------------------------------------------------
 * Presence state machine. One probe per poll; the caller acts on the returned event and reports
 * the outcome back (connected / scanout_failed).
 * ------------------------------------------------------------------------------------------ */
enum class State : uint8_t {
    kAbsent,    /* nothing answers on DDC, macOS was told: no display */
    kNoScanout, /* a monitor answers, but the firmware gave no framebuffer yet: no display */
    kConnected, /* scanout running, macOS was told: display connected */
};

// malum_hotplug=0 (default) disables detection and keeps the boot display online;
// malum_hotplug=2 forces the initial connected report for diagnostics while still polling.
constexpr bool connected_at_boot(bool scanout_up, uint32_t hotplug_mode) noexcept {
    return scanout_up || hotplug_mode == 0u || hotplug_mode == 2u;
}

enum class Event : uint8_t {
    kNone,
    kConnect,    /* monitor confirmed: read its EDID, bring up scanout, then connected()/scanout_failed() */
    kRetry,      /* kNoScanout: time to ask the firmware for a framebuffer again */
    kChanged,    /* another monitor (other EDID identity), or first EDID of a display driven without one */
    kDisconnect, /* the monitor stopped answering: tell macOS */
};

inline const char *event_name(Event e) noexcept {
    switch (e) {
    case Event::kNone:
        return "none";
    case Event::kConnect:
        return "connect";
    case Event::kRetry:
        return "retry";
    case Event::kChanged:
        return "changed";
    case Event::kDisconnect:
        return "disconnect";
    }
    return "?";
}

struct Monitor {
    /* Two answers in a row before a monitor counts as attached. */
    static constexpr uint32_t kConnectConfirm = 2u;
    /* Three missed polls (2 s apart) before a connected monitor counts as removed. */
    static constexpr uint32_t kRemoveConfirm = 3u;
    static constexpr uint32_t kPollAbsentMs = 1000u;
    static constexpr uint32_t kPollConnectedMs = 2000u;
    static constexpr uint32_t kRetryScanoutMs = 5000u;

    State state = State::kAbsent;
    /* The connection was seen on DDC. A display that the firmware drives without a readable
     * EDID is never reported removed because DDC is silent. */
    bool ddc_seen = false;
    EdidId id{};      /* identity of the connected (or kNoScanout) monitor */
    EdidId pending{}; /* identity seen by the last answering probe(s) */
    uint32_t ok_streak = 0u;
    uint32_t fail_streak = 0u;
    uint32_t since_retry_ms = 0u;

    /* Boot state as register_display() left it. */
    void boot(bool scanout_up, bool edid_read, const EdidId &boot_id) noexcept {
        state = scanout_up ? State::kConnected : (edid_read ? State::kNoScanout : State::kAbsent);
        ddc_seen = edid_read;
        id = boot_id;
        pending = boot_id;
        ok_streak = edid_read ? kConnectConfirm : 0u;
        fail_streak = 0u;
        since_retry_ms = 0u;
    }

    uint32_t poll_interval_ms() const noexcept {
        return (state == State::kConnected) ? kPollConnectedMs : kPollAbsentMs;
    }

    /* One DDC probe result. `answered` = EDID header read; `seen` = its identity. */
    Event on_probe(bool answered, const EdidId &seen, uint32_t elapsed_ms) noexcept {
        if (!answered) {
            ok_streak = 0u;
            pending = EdidId{};
            switch (state) {
            case State::kAbsent:
                return Event::kNone;
            case State::kNoScanout:
                if (++fail_streak >= kRemoveConfirm) {
                    state = State::kAbsent;
                    fail_streak = 0u;
                    id = EdidId{};
                    ddc_seen = false;
                }
                return Event::kNone;
            case State::kConnected:
                if (!ddc_seen) return Event::kNone;
                if (++fail_streak >= kRemoveConfirm) {
                    state = State::kAbsent;
                    fail_streak = 0u;
                    ddc_seen = false;
                    id = EdidId{};
                    return Event::kDisconnect;
                }
                return Event::kNone;
            }
            return Event::kNone;
        }

        fail_streak = 0u;
        if (ok_streak == 0u || !same_id(pending, seen)) {
            pending = seen;
            ok_streak = 1u;
        } else if (ok_streak < kConnectConfirm) {
            ++ok_streak;
        }
        const bool confirmed = ok_streak >= kConnectConfirm;

        switch (state) {
        case State::kAbsent:
            return confirmed ? Event::kConnect : Event::kNone;
        case State::kNoScanout:
            if (confirmed && !same_id(id, seen)) {
                since_retry_ms = 0u;
                return Event::kConnect;
            }
            since_retry_ms += elapsed_ms;
            if (since_retry_ms >= kRetryScanoutMs) {
                since_retry_ms = 0u;
                return Event::kRetry;
            }
            return Event::kNone;
        case State::kConnected:
            if (!ddc_seen) {
                if (!confirmed) return Event::kNone;
                ddc_seen = true;
                id = seen;
                return Event::kChanged;
            }
            if (confirmed && !same_id(id, seen)) {
                id = seen;
                return Event::kChanged;
            }
            return Event::kNone;
        }
        return Event::kNone;
    }

    void connected(const EdidId &now_id) noexcept {
        state = State::kConnected;
        ddc_seen = now_id.valid;
        id = now_id;
        pending = now_id;
        fail_streak = 0u;
        since_retry_ms = 0u;
    }

    void scanout_failed(const EdidId &now_id) noexcept {
        state = State::kNoScanout;
        ddc_seen = now_id.valid;
        id = now_id;
        since_retry_ms = 0u;
    }

    void disconnected() noexcept {
        state = State::kAbsent;
        ddc_seen = false;
        id = EdidId{};
        fail_streak = 0u;
        since_retry_ms = 0u;
    }
};

/* --------------------------------------------------------------------------------------------
 * Scanout mode selection & pi5_res=WxH parser.
 * ------------------------------------------------------------------------------------------ */
struct Mode {
    uint32_t w;
    uint32_t h;
};

inline constexpr bool mode_ok(uint32_t w, uint32_t h) noexcept {
    return w >= 640u && w <= 3840u && h >= 480u && h <= 2160u;
}

inline bool parse_resolution_arg(const char *arg, uint32_t &out_w, uint32_t &out_h) noexcept {
    if (!arg || !arg[0]) return false;
    uint32_t w = 0u;
    uint32_t h = 0u;
    uint32_t i = 0u;
    if (arg[i] < '0' || arg[i] > '9') return false;
    while (arg[i] >= '0' && arg[i] <= '9') {
        if (w > 10000u) return false;
        w = w * 10u + static_cast<uint32_t>(arg[i] - '0');
        ++i;
    }
    if (arg[i] != 'x' && arg[i] != 'X') return false;
    ++i;
    if (arg[i] < '0' || arg[i] > '9') return false;
    while (arg[i] >= '0' && arg[i] <= '9') {
        if (h > 10000u) return false;
        h = h * 10u + static_cast<uint32_t>(arg[i] - '0');
        ++i;
    }
    if (arg[i] != '\0') return false;
    if (!mode_ok(w, h)) return false;
    out_w = w;
    out_h = h;
    return true;
}

/* Framebuffer sizes to ask the firmware for, in order: pi5_res boot-arg, the monitor's preferred
 * EDID mode, 1920x1080, 1024x768. Duplicates and out-of-range sizes are dropped. */
inline uint32_t scanout_candidates(uint32_t boot_w, uint32_t boot_h, uint32_t edid_w, uint32_t edid_h,
                                   Mode out[4]) noexcept {
    uint32_t n = 0u;
    const Mode wanted[4] = {{boot_w, boot_h}, {edid_w, edid_h}, {1920u, 1080u}, {1024u, 768u}};
    for (const Mode &m : wanted) {
        if (!mode_ok(m.w, m.h)) continue;
        bool dup = false;
        for (uint32_t i = 0u; i < n; ++i)
            dup = dup || (out[i].w == m.w && out[i].h == m.h);
        if (!dup) out[n++] = m;
    }
    return n;
}

inline bool needs_new_scanout(bool fb_is_firmware, uint32_t fb_w, uint32_t fb_h, const Mode &want) noexcept {
    return !fb_is_firmware || fb_w != want.w || fb_h != want.h;
}

/* --------------------------------------------------------------------------------------------
 * Notification registrations of the IOMobileFramebuffer user clients (legacy malum_iomfb_old=1).
 * ------------------------------------------------------------------------------------------ */
inline constexpr uint32_t kNotifyTypes = 12u;
inline constexpr uint32_t kNotifyHotPlug = 0u;
inline constexpr uint32_t kMaxNotifyClients = 16u;

inline constexpr int32_t kRetSuccess = 0;
inline constexpr int32_t kRetBadArgument = static_cast<int32_t>(0xe00002c2u);
inline constexpr int32_t kRetNoResources = static_cast<int32_t>(0xe00002beu);
inline constexpr int32_t kRetNotReady = static_cast<int32_t>(0xe00002d8u);
inline constexpr int32_t kRetNotOpen = static_cast<int32_t>(0xe00002cdu);

template <typename Port> struct NotifyClient {
    const void *uc;
    Port *ports[kNotifyTypes];
    uint64_t hotplug_callback;
    uint64_t hotplug_refcon;
    uint64_t hotplug_ref[8];
    bool hotplug_armed;
};

template <typename Port> struct NotifyTable {
    NotifyClient<Port> c[kMaxNotifyClients]{};

    NotifyClient<Port> *find(const void *uc) noexcept {
        for (auto &e : c) {
            if (e.uc == uc && uc) return &e;
        }
        return nullptr;
    }

    NotifyClient<Port> *find_or_add(const void *uc) noexcept {
        if (NotifyClient<Port> *e = find(uc)) return e;
        for (auto &e : c) {
            if (!e.uc) {
                e = NotifyClient<Port>{};
                e.uc = uc;
                return &e;
            }
        }
        return nullptr;
    }

    /* The caller holds the client's lock, so `closed` cannot change before the port is in. */
    template <typename Release>
    int32_t register_port_if_open(bool closed, const void *uc, uint32_t type, Port *port,
                                  Release release) noexcept {
        if (closed) return kRetNotOpen;
        return register_port(uc, type, port, release);
    }

    template <typename Release>
    int32_t register_port(const void *uc, uint32_t type, Port *port, Release release) noexcept {
        if (type >= kNotifyTypes || !uc) return kRetBadArgument;
        NotifyClient<Port> *e = find_or_add(uc);
        if (!e) return kRetNoResources;
        if (e->ports[type] != port) {
            if (e->ports[type]) release(e->ports[type]);
            if (type == kNotifyHotPlug) e->hotplug_armed = false;
        }
        e->ports[type] = port;
        return kRetSuccess;
    }

    template <typename MakeRef>
    int32_t set_notify(const void *uc, uint64_t callback, uint64_t refcon, uint32_t type,
                       MakeRef make_ref) noexcept {
        if (type >= kNotifyTypes) return kRetBadArgument;
        if (type != kNotifyHotPlug) return kRetSuccess;
        NotifyClient<Port> *e = find(uc);
        if (callback == 0u) {
            if (e) e->hotplug_armed = false;
            return kRetSuccess;
        }
        if (!e || !e->ports[kNotifyHotPlug]) return kRetNotReady;
        e->hotplug_callback = callback;
        e->hotplug_refcon = refcon;
        for (uint32_t i = 0u; i < 8u; ++i)
            e->hotplug_ref[i] = 0u;
        make_ref(e->ports[kNotifyHotPlug], callback, refcon, e->hotplug_ref);
        e->hotplug_armed = true;
        return kRetSuccess;
    }

    template <typename Release> void remove(const void *uc, Release release) noexcept {
        NotifyClient<Port> *e = find(uc);
        if (!e) return;
        for (uint32_t t = 0u; t < kNotifyTypes; ++t) {
            if (e->ports[t]) release(e->ports[t]);
        }
        *e = NotifyClient<Port>{};
    }

    template <typename Send> uint32_t for_each_hotplug(Send send) noexcept {
        uint32_t n = 0u;
        for (auto &e : c) {
            if (e.uc && e.hotplug_armed && e.ports[kNotifyHotPlug]) {
                send(e);
                ++n;
            }
        }
        return n;
    }
};

} // namespace ravyn::display::hotplug
