// Host test driver for Phase 12 display headers:
//   - core/kext/display_hotplug.hpp
//   - drivers/bcm2712/display_scanout.hpp
//   - core/kext/display_modes.hpp

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>

#include "display_hotplug.hpp"
#include "display_modes.hpp"
#include "display_scanout.hpp"

namespace {

using namespace malum::display;

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (0)

void make_edid_header(uint8_t edid[128], uint8_t mfg0, uint8_t mfg1, uint16_t prod, uint32_t serial) {
    std::memset(edid, 0, 128);
    static constexpr uint8_t kHdr[8] = {0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00};
    std::memcpy(edid, kHdr, 8);
    edid[8] = mfg0;
    edid[9] = mfg1;
    edid[10] = static_cast<uint8_t>(prod & 0xffu);
    edid[11] = static_cast<uint8_t>((prod >> 8) & 0xffu);
    edid[12] = static_cast<uint8_t>(serial & 0xffu);
    edid[13] = static_cast<uint8_t>((serial >> 8) & 0xffu);
    edid[14] = static_cast<uint8_t>((serial >> 16) & 0xffu);
    edid[15] = static_cast<uint8_t>((serial >> 24) & 0xffu);
}

void write_dtd(uint8_t d[18], uint32_t pclk_10khz, uint32_t hact, uint32_t hbl, uint32_t vact, uint32_t vbl,
               uint32_t hfp, uint32_t hsw, uint32_t vfp, uint32_t vsw) {
    std::memset(d, 0, 18);
    d[0] = static_cast<uint8_t>(pclk_10khz & 0xffu);
    d[1] = static_cast<uint8_t>((pclk_10khz >> 8) & 0xffu);
    d[2] = static_cast<uint8_t>(hact & 0xffu);
    d[3] = static_cast<uint8_t>(hbl & 0xffu);
    d[4] = static_cast<uint8_t>((((hact >> 8) & 0x0fu) << 4) | ((hbl >> 8) & 0x0fu));
    d[5] = static_cast<uint8_t>(vact & 0xffu);
    d[6] = static_cast<uint8_t>(vbl & 0xffu);
    d[7] = static_cast<uint8_t>((((vact >> 8) & 0x0fu) << 4) | ((vbl >> 8) & 0x0fu));
    d[8] = static_cast<uint8_t>(hfp & 0xffu);
    d[9] = static_cast<uint8_t>(hsw & 0xffu);
    d[10] = static_cast<uint8_t>(((vfp & 0x0fu) << 4) | (vsw & 0x0fu));
    d[11] = static_cast<uint8_t>((((hfp >> 8) & 0x03u) << 6) | (((hsw >> 8) & 0x03u) << 4) |
                                 (((vfp >> 4) & 0x03u) << 2) | ((vsw >> 4) & 0x03u));
}

void test_hotplug_identity() {
    CHECK(hotplug::hdmi_port_for_display_id(2u) == 0);
    CHECK(hotplug::hdmi_port_for_display_id(7u) == 1);
    CHECK(hotplug::hdmi_port_for_display_id(0u) == -1);
    CHECK(hotplug::hdmi_port_for_display_id(3u) == -1);

    uint8_t edid_a[128]{};
    CHECK(!hotplug::edid_header_ok(nullptr));
    CHECK(!hotplug::edid_header_ok(edid_a));

    make_edid_header(edid_a, 0x10u, 0xacu, 0x4123u, 0x11223344u);
    CHECK(hotplug::edid_header_ok(edid_a));
    const hotplug::EdidId id_a = hotplug::edid_id_from(edid_a, 0u);
    CHECK(id_a.valid);
    CHECK(id_a.port == 0u);

    const hotplug::EdidId id_a_port1 = hotplug::edid_id_from(edid_a, 1u);
    CHECK(id_a_port1.valid);
    CHECK(!hotplug::same_id(id_a, id_a_port1));

    uint8_t edid_b[128]{};
    make_edid_header(edid_b, 0x10u, 0xacu, 0x4123u, 0x55667788u);
    const hotplug::EdidId id_b = hotplug::edid_id_from(edid_b, 0u);
    CHECK(!hotplug::same_id(id_a, id_b));
    CHECK(hotplug::same_id(id_a, hotplug::edid_id_from(edid_a, 0u)));

    CHECK(hotplug::connected_at_boot(true, 0u));
    CHECK(hotplug::connected_at_boot(false, 0u));
    CHECK(hotplug::connected_at_boot(false, 2u));
    CHECK(!hotplug::connected_at_boot(false, 1u));
}

void test_hotplug_monitor() {
    uint8_t edid_a[128]{};
    uint8_t edid_b[128]{};
    make_edid_header(edid_a, 0x10u, 0xacu, 0x1001u, 1u);
    make_edid_header(edid_b, 0x1eu, 0x6du, 0x2002u, 2u);
    const hotplug::EdidId id_a = hotplug::edid_id_from(edid_a, 0u);
    const hotplug::EdidId id_b = hotplug::edid_id_from(edid_b, 0u);
    const hotplug::EdidId id_a_p1 = hotplug::edid_id_from(edid_a, 1u);
    const hotplug::EdidId none{};

    // 1. Headless boot -> connect debounce (2 consecutive polls) -> disconnect debounce (3 misses)
    hotplug::Monitor m{};
    m.boot(false, false, none);
    CHECK(m.state == hotplug::State::kAbsent);
    CHECK(m.poll_interval_ms() == hotplug::Monitor::kPollAbsentMs);

    // Single-poll flicker must be ignored
    CHECK(m.on_probe(true, id_a, 1000u) == hotplug::Event::kNone);
    CHECK(m.state == hotplug::State::kAbsent);
    CHECK(m.on_probe(false, none, 1000u) == hotplug::Event::kNone);
    CHECK(m.state == hotplug::State::kAbsent);

    // Alternating IDs never confirm
    CHECK(m.on_probe(true, id_a, 1000u) == hotplug::Event::kNone);
    CHECK(m.on_probe(true, id_b, 1000u) == hotplug::Event::kNone);
    CHECK(m.state == hotplug::State::kAbsent);

    // Second consecutive id_b confirms connection
    CHECK(m.on_probe(true, id_b, 1000u) == hotplug::Event::kConnect);
    m.connected(id_b);
    CHECK(m.state == hotplug::State::kConnected);
    CHECK(m.poll_interval_ms() == hotplug::Monitor::kPollConnectedMs);

    // 2 misses do not disconnect, 3rd miss disconnects
    CHECK(m.on_probe(false, none, 2000u) == hotplug::Event::kNone);
    CHECK(m.on_probe(false, none, 2000u) == hotplug::Event::kNone);
    CHECK(m.state == hotplug::State::kConnected);
    CHECK(m.on_probe(false, none, 2000u) == hotplug::Event::kDisconnect);
    CHECK(m.state == hotplug::State::kAbsent);

    // Replug id_a
    CHECK(m.on_probe(true, id_a, 1000u) == hotplug::Event::kNone);
    CHECK(m.on_probe(true, id_a, 1000u) == hotplug::Event::kConnect);
    m.connected(id_a);
    CHECK(m.state == hotplug::State::kConnected);

    // Monitor swap (id_a -> id_b) requires 2 consecutive polls
    CHECK(m.on_probe(true, id_b, 2000u) == hotplug::Event::kNone);
    CHECK(m.on_probe(true, id_b, 2000u) == hotplug::Event::kChanged);
    CHECK(hotplug::same_id(m.id, id_b));

    // Port change (id_b on port 0 -> id_a on port 1)
    CHECK(m.on_probe(true, id_a_p1, 2000u) == hotplug::Event::kNone);
    CHECK(m.on_probe(true, id_a_p1, 2000u) == hotplug::Event::kChanged);
    CHECK(m.id.port == 1u);

    // 2. Firmware display without DDC at boot
    hotplug::Monitor fw{};
    fw.boot(true, false, none);
    CHECK(fw.state == hotplug::State::kConnected);
    CHECK(!fw.ddc_seen);
    // Repeated DDC misses must NOT disconnect if DDC was never seen
    for (int i = 0; i < 10; ++i) {
        CHECK(fw.on_probe(false, none, 2000u) == hotplug::Event::kNone);
    }
    CHECK(fw.state == hotplug::State::kConnected);
    // First DDC sighting latches ID after confirm and emits kChanged
    CHECK(fw.on_probe(true, id_a, 2000u) == hotplug::Event::kNone);
    CHECK(fw.on_probe(true, id_a, 2000u) == hotplug::Event::kChanged);
    CHECK(fw.ddc_seen);
    CHECK(hotplug::same_id(fw.id, id_a));
    // Now 3 misses DO disconnect
    CHECK(fw.on_probe(false, none, 2000u) == hotplug::Event::kNone);
    CHECK(fw.on_probe(false, none, 2000u) == hotplug::Event::kNone);
    CHECK(fw.on_probe(false, none, 2000u) == hotplug::Event::kDisconnect);

    // 3. Boot EDID present but no firmware framebuffer -> kNoScanout retry
    hotplug::Monitor retry{};
    retry.boot(false, true, id_a);
    CHECK(retry.state == hotplug::State::kNoScanout);
    CHECK(retry.poll_interval_ms() == hotplug::Monitor::kPollAbsentMs);
    CHECK(retry.on_probe(true, id_a, 2000u) == hotplug::Event::kNone);
    CHECK(retry.on_probe(true, id_a, 3000u) == hotplug::Event::kRetry);
    retry.connected(id_a);
    CHECK(retry.state == hotplug::State::kConnected);
    retry.scanout_failed(id_a);
    CHECK(retry.state == hotplug::State::kNoScanout);
}

void test_hotplug_modes_and_notify() {
    uint32_t w = 0u, h = 0u;
    CHECK(hotplug::parse_resolution_arg("1920x1080", w, h));
    CHECK(w == 1920u && h == 1080u);
    CHECK(hotplug::parse_resolution_arg("1280X720", w, h));
    CHECK(w == 1280u && h == 720u);
    CHECK(!hotplug::parse_resolution_arg("", w, h));
    CHECK(!hotplug::parse_resolution_arg("100x100", w, h));
    CHECK(!hotplug::parse_resolution_arg("1920x1080x60", w, h));
    CHECK(!hotplug::parse_resolution_arg("99999x99999", w, h));

    hotplug::Mode cands[4]{};
    const uint32_t n = hotplug::scanout_candidates(1920u, 1080u, 1280u, 720u, cands);
    CHECK(n == 3u);
    CHECK(cands[0].w == 1920u && cands[0].h == 1080u);
    CHECK(cands[1].w == 1280u && cands[1].h == 720u);
    CHECK(cands[2].w == 1024u && cands[2].h == 768u);

    CHECK(!hotplug::needs_new_scanout(true, 1920u, 1080u, {1920u, 1080u}));
    CHECK(hotplug::needs_new_scanout(true, 1920u, 1080u, {1280u, 720u}));
    CHECK(hotplug::needs_new_scanout(false, 1920u, 1080u, {1920u, 1080u}));

    // NotifyTable
    hotplug::NotifyTable<int> tbl{};
    int client1 = 1, client2 = 2;
    int port1 = 10, port2 = 20;
    int released = 0;

    CHECK(tbl.register_port(&client1, hotplug::kNotifyHotPlug, &port1, [&](int *p) { released = *p; }) ==
          hotplug::kRetSuccess);
    CHECK(released == 0);

    // Replace port1 with port2 -> port1 released
    CHECK(tbl.register_port(&client1, hotplug::kNotifyHotPlug, &port2, [&](int *p) { released = *p; }) ==
          hotplug::kRetSuccess);
    CHECK(released == 10);

    // Invalid type rejected
    CHECK(tbl.register_port(&client1, hotplug::kNotifyTypes, &port1, [&](int *) {}) ==
          hotplug::kRetBadArgument);

    // Set notify without registered port fails with kRetNotReady
    CHECK(tbl.set_notify(&client2, 0x1000u, 0x2000u, hotplug::kNotifyHotPlug,
                         [](int *, uint64_t, uint64_t, uint64_t[8]) {}) == hotplug::kRetNotReady);

    // Set notify on client1 succeeds
    CHECK(tbl.set_notify(&client1, 0x1234u, 0x5678u, hotplug::kNotifyHotPlug,
                         [](int *, uint64_t cb, uint64_t ref, uint64_t out[8]) {
                             out[0] = cb;
                             out[1] = ref;
                         }) == hotplug::kRetSuccess);

    uint32_t seen = 0u;
    uint64_t seen_cb = 0u;
    (void)tbl.for_each_hotplug([&](hotplug::NotifyClient<int> &e) {
        ++seen;
        seen_cb = e.hotplug_ref[0];
    });
    CHECK(seen == 1u && seen_cb == 0x1234u);

    // Remove releases port2
    released = 0;
    tbl.remove(&client1, [&](int *p) { released = *p; });
    CHECK(released == 20);
    seen = 0u;
    (void)tbl.for_each_hotplug([&](hotplug::NotifyClient<int> &) { ++seen; });
    CHECK(seen == 0u);
}

void test_scanout_and_cursor() {
    // channel / over premultiplied alpha
    CHECK(scanout::over(0x00000000u, 0xff112233u) == 0xff112233u);
    CHECK(scanout::over(0xffaabbccu, 0xff112233u) == 0xffaabbccu);
    // Half alpha premultiplied white (128,128,128,128) over opaque black (255,0,0,0)
    const uint32_t mid = scanout::over(0x80808080u, 0xff000000u);
    CHECK((mid & 0xffu) == 0x80u);
    CHECK(((mid >> 24) & 0xffu) == 0xffu);

    // Samples 2x upscaling (src=4 -> dst=8)
    scanout::Samples s(4u, 8u);
    CHECK(s.index == 0u);
    s.advance();
    CHECK(s.index == 0u);
    s.advance();
    CHECK(s.index == 1u);

    // Canvas clear + draw
    alignas(8) uint8_t fb_raw[16 * 16 * 4]{};
    auto fb_px = [&](size_t idx) {
        uint32_t v = 0u;
        std::memcpy(&v, fb_raw + idx * 4u, 4u);
        return v;
    };
    scanout::Canvas canvas{fb_raw, 16u, 16u, 16u * 4u};
    canvas.clear(0xff000000u);
    CHECK(fb_px(0) == 0xff000000u && fb_px(255) == 0xff000000u);

    uint32_t src_px[4 * 4]{};
    for (auto &px : src_px)
        px = 0x80404040u;
    const scanout::Image img{reinterpret_cast<const uint8_t *>(src_px), 4u, 4u, 4u * 4u, sizeof(src_px)};
    CHECK(canvas.draw(img, {0, 0, 4, 4}, {2, 2, 8, 8}, false));
    CHECK(fb_px(0) == 0xff000000u);
    CHECK((fb_px(2 * 16 + 2) & 0xffu) == 0x40u);
    CHECK((fb_px(9 * 16 + 9) & 0xffu) == 0x40u);
    CHECK(fb_px(10 * 16 + 10) == 0xff000000u);

    // cursor::Plane clipping and overflow safety (unscaled 64x64 bitmap)
    const auto place = [](scanout::Rect r) {
        return cursor::Plane({nullptr, r, r.width, r.height}, 1920u, 1080u, 0u, 0x490cc007u, 0u, 0x690u);
    };
    const auto pl = place({10, 20, 64, 64});
    CHECK(pl.size == 9u && pl.words[0] == 0x4900c007u);
    CHECK(pl.words[1] == ((20u << 16) | 10u));
    CHECK(pl.words[3] == ((63u << 16) | 63u));
    CHECK(pl.words[6] == 0u);
    CHECK(pl.words[7] == cursor::row_bytes(64u));

    // Partial negative clip
    const auto clip = place({-16, -8, 64, 64});
    CHECK(clip.words[1] == 0u);
    CHECK(clip.words[3] == (((56u - 1u) << 16) | (48u - 1u)));
    CHECK(clip.words[6] == 8u * cursor::row_bytes(64u) + 16u * 4u);

    // Overflow safety with INT32_MIN / INT32_MAX
    CHECK(!place({INT32_MIN, 0, 64, 64}).size);
    CHECK(!place({INT32_MAX, 0, 64, 64}).size);
    CHECK(!place({1920, 0, 64, 64}).size);
    CHECK(!place({0, 0, 0, 64}).size);

    // cursor::Update::read and accepts
    uint32_t rec[0x160u / 4u]{};
    rec[0x150u / 4u] = 0u;
    rec[0x9cu / 4u + cursor::layer] = 42u;
    // src rect at 0xac + layer*16
    rec[0xacu / 4u + cursor::layer * 4u + 0u] = 0u;
    rec[0xacu / 4u + cursor::layer * 4u + 1u] = 0u;
    rec[0xacu / 4u + cursor::layer * 4u + 2u] = 64u;
    rec[0xacu / 4u + cursor::layer * 4u + 3u] = 64u;
    // dst rect at 0x10c + layer*16
    rec[0x10cu / 4u + cursor::layer * 4u + 0u] = 100u;
    rec[0x10cu / 4u + cursor::layer * 4u + 1u] = 200u;
    rec[0x10cu / 4u + cursor::layer * 4u + 2u] = 128u;
    rec[0x10cu / 4u + cursor::layer * 4u + 3u] = 128u;

    const cursor::Update upd = cursor::Update::read(rec);
    CHECK(upd.surface == 42u);
    CHECK(upd.source.width == 64 && upd.source.height == 64);
    CHECK(upd.destination.x == 100 && upd.destination.y == 200);
    CHECK(upd.destination.width == 128 && upd.destination.height == 128);

    std::vector<uint32_t> cur_src(64u * 64u, 0xff112233u);
    const scanout::Image cur_img{reinterpret_cast<const uint8_t *>(cur_src.data()), 64u, 64u, 64u * 4u,
                                 cur_src.size() * sizeof(uint32_t)};
    CHECK(upd.accepts(cur_img, 0x42475241u));
    CHECK(!upd.accepts(cur_img, 0x52474241u));

    // cursor::Snapshot refresh + unscaled upload (the HVS scales 64x64 -> 128x128)
    std::vector<uint32_t> snap_buf(cursor::source_side * cursor::source_side, 0u);
    cursor::Snapshot snap{snap_buf.data(), {}, 0, 0};
    const uint32_t dst_row_words = cursor::row_bytes(64u) / sizeof(uint32_t);
    std::vector<uint32_t> bank(dst_row_words * 64u, 0u);
    CHECK(snap.refresh(upd, cur_img) == cursor::Snapshot::bitmap);
    snap.upload(bank.data());
    CHECK(bank[0] == 0xff112233u && bank[63u * dst_row_words + 63u] == 0xff112233u);

    // Straight alpha in, premultiplied out: the arrow's white outline at 90 of 255, and pixels that stay
    static_assert(cursor::premultiply(0x5af1f1f1u) == 0x5a555555u && cursor::premultiply(0x00ffffffu) == 0u);
    static_assert(cursor::premultiply(0xff3377aau) == 0xff3377aau &&
                  cursor::premultiply(0x80000000u) == 0x80000000u);
    const uint32_t kept = snap_buf[0];
    snap_buf[0] = 0x80665544u;
    snap.upload(bank.data());
    CHECK(bank[0] == 0x80332b22u && bank[1] == 0xff112233u);
    snap_buf[0] = kept;

    // Geometry-only update and unchanged update
    cursor::Update moved = upd;
    moved.destination.x = 150;
    CHECK(snap.refresh(moved, cur_img) == cursor::Snapshot::geometry);
    CHECK(snap.refresh(moved, cur_img) == cursor::Snapshot::unchanged);

    // Storage::available
    cursor::Storage st{{0u, 1u, 2u}, 0u};
    CHECK(st.available(0u, 1u) == 2u);
    CHECK(st.available(1u, 2u) == 0u);
}

// Two-buffer scanout readiness after flips. Each flip writes the new buffer's address into the
// primary plane, so with buffer 1 in front the plane holds buffer 1, and that is consistent.
// (Regression: the check compared the plane with buffer 0 only, so the second acquire after the
// first flip turned the scanout off and left the screen on that first frame.)
void test_scanout_front_plane() {
    constexpr uint64_t fb0 = 0x54730000ULL;   // KMS DRAM framebuffer (buffer 0)
    constexpr uint64_t fb1 = 0x5ab60000ULL;   // second scanout buffer (buffer 1)
    constexpr uint64_t high = 0x100000000ULL; // the plane word holds address bits 31:0 only
    const auto lo = [](uint64_t a) { return static_cast<uint32_t>(a & 0xffffffffu); };

    // boot: buffer 0 in front
    CHECK(scanout::plane_on_front(lo(fb0), 0u, fb0, fb1));
    CHECK(!scanout::plane_on_front(lo(fb1), 0u, fb0, fb1));
    // after flip #1: buffer 1 in front, plane rewritten to buffer 1
    CHECK(scanout::plane_on_front(lo(fb1), 1u, fb0, fb1));
    CHECK(!scanout::plane_on_front(lo(fb0), 1u, fb0, fb1));
    // flip #2 back to buffer 0
    CHECK(scanout::plane_on_front(lo(fb0), 0u, fb0, fb1));
    // buffer 1 cannot be in front without a second buffer; no framebuffer matches nothing
    CHECK(!scanout::plane_on_front(0u, 1u, fb0, 0u));
    CHECK(!scanout::plane_on_front(0u, 0u, 0u, fb1));
    // only the low 30 bits are compared (the boot list match does the same)
    CHECK(scanout::plane_on_front(lo(fb0) | 0xc0000000u, 0u, fb0, fb1));
    CHECK(scanout::plane_on_front(lo(fb1), 1u, fb0, fb1 + high));
}

void test_display_modes_hidpi() {
    uint8_t edid[128]{};
    make_edid_header(edid, 0x10u, 0xacu, 0x4001u, 1u);
    // DTD 0: 1920x1080@60Hz (148.50 MHz, hbl=280, vbl=45, hfp=88, hsw=44, vfp=4, vsw=5)
    write_dtd(edid + 54, 14850u, 1920u, 280u, 1080u, 45u, 88u, 44u, 4u, 5u);
    // DTD 1: 1280x720@60Hz (74.25 MHz, hbl=370, vbl=30, hfp=110, hsw=40, vfp=5, vsw=5)
    write_dtd(edid + 72, 7425u, 1280u, 370u, 720u, 30u, 110u, 40u, 5u, 5u);
    // Standard timing 0: 1600x900@60Hz ((1600/8)-31 = 169, aspect 16:9 = 0b11, rate 60-60 = 0)
    edid[38] = 169u;
    edid[39] = 0xc0u;
    // Established timing: 1024x768@60Hz (byte 36 bit 3)
    edid[36] = 0x08u;

    modes::TimingEntry dtd0{};
    CHECK(modes::parse_dtd(edid + 54, dtd0));
    CHECK(dtd0.width == 1920u && dtd0.height == 1080u);
    CHECK(dtd0.refresh_mhz == 60000u);
    CHECK(dtd0.pclk_hz == 148500000u);

    // Single-mode (default malum_hidpi=0)
    modes::ModeTable single{};
    single.build(1920u, 1080u, 60000u, edid, false);
    CHECK(single.count == 1u);
    CHECK(single.entries[0].preferred);
    CHECK(single.entries[0].width == 1920u && single.entries[0].height == 1080u);

    // Multi-mode (malum_hidpi=1)
    modes::ModeTable multi{};
    multi.build(1920u, 1080u, 60000u, edid, true);
    CHECK(multi.count >= 4u);
    CHECK(multi.entries[0].preferred);
    CHECK(multi.find_by_id(multi.entries[0].timing_id) == &multi.entries[0]);
    CHECK(multi.find_by_id(99999u) == nullptr);

    // Verify no duplicate (width, height, refresh)
    for (uint32_t i = 0u; i < multi.count; ++i) {
        for (uint32_t j = i + 1u; j < multi.count; ++j) {
            CHECK(!(multi.entries[i].width == multi.entries[j].width &&
                    multi.entries[i].height == multi.entries[j].height &&
                    multi.entries[i].refresh_mhz == multi.entries[j].refresh_mhz));
        }
    }

    // Headless multi-mode fallback (no EDID)
    modes::ModeTable headless{};
    headless.build(1920u, 1080u, 60000u, nullptr, true);
    CHECK(headless.count >= 3u);
    CHECK(headless.entries[0].width == 1920u && headless.entries[0].height == 1080u);

    // build_av_timing check
    modes::AvTiming td{};
    modes::build_av_timing(multi.entries[0], td);
    CHECK(td.h.active == 1920u && td.v.active == 1080u);
    CHECK(td.h.total == 2200u && td.v.total == 1125u);
    CHECK(td.v.sync_rate == static_cast<int32_t>(60u << 16));
    CHECK(td.h.sync_rate > 0);
}

} // namespace

void test_notify_table_locking() {
    struct MockPort {
        std::atomic<bool> alive{true};
    };

    // A closed client is never inserted into the NotifyTable.
    hotplug::NotifyTable<MockPort> tbl{};
    MockPort p0{};
    int uc0 = 1;
    CHECK(tbl.register_port_if_open(true, &uc0, hotplug::kNotifyHotPlug, &p0, [](MockPort *) {}) ==
          hotplug::kRetNotOpen);
    CHECK(tbl.find(&uc0) == nullptr);

    // Hot-plug delivery under the table lock vs. client close: never a released port.
    std::mutex notify_mtx;
    std::atomic<bool> stop{false};
    std::atomic<bool> uaf_detected{false};
    std::thread sender([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            std::lock_guard<std::mutex> lk(notify_mtx);
            (void)tbl.for_each_hotplug([&](hotplug::NotifyClient<MockPort> &e) {
                auto *port = reinterpret_cast<MockPort *>(static_cast<uintptr_t>(e.hotplug_ref[0]));
                if (!port || !port->alive.load(std::memory_order_acquire))
                    uaf_detected.store(true, std::memory_order_release);
            });
        }
    });
    for (int iter = 0; iter < 500; ++iter) {
        auto *port = new MockPort{};
        int client_token = iter + 1;
        {
            std::lock_guard<std::mutex> lk(notify_mtx);
            CHECK(tbl.register_port_if_open(false, &client_token, hotplug::kNotifyHotPlug, port,
                                            [](MockPort *) {}) == hotplug::kRetSuccess);
            CHECK(tbl.set_notify(&client_token, 0x1000u, 0x2000u, hotplug::kNotifyHotPlug,
                                 [](MockPort *p, uint64_t, uint64_t, uint64_t out[8]) {
                                     out[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
                                 }) == hotplug::kRetSuccess);
        }
        std::this_thread::yield();
        MockPort *dropped = nullptr;
        {
            std::lock_guard<std::mutex> lk(notify_mtx);
            tbl.remove(&client_token, [&](MockPort *p) { dropped = p; });
        }
        CHECK(dropped == port);
        dropped->alive.store(false, std::memory_order_release);
        delete dropped;
    }
    stop.store(true, std::memory_order_release);
    sender.join();
    CHECK(!uaf_detected.load(std::memory_order_acquire));
}

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <case>\n", argv[0]);
        return 2;
    }
    const char *c = argv[1];
    if (std::strcmp(c, "hotplug_identity") == 0) {
        test_hotplug_identity();
    } else if (std::strcmp(c, "hotplug_monitor") == 0) {
        test_hotplug_monitor();
    } else if (std::strcmp(c, "hotplug_modes_and_notify") == 0) {
        test_hotplug_modes_and_notify();
    } else if (std::strcmp(c, "scanout_and_cursor") == 0) {
        test_scanout_and_cursor();
    } else if (std::strcmp(c, "scanout_front_plane") == 0) {
        test_scanout_front_plane();
    } else if (std::strcmp(c, "display_modes_hidpi") == 0) {
        test_display_modes_hidpi();
    } else if (std::strcmp(c, "notify_table_locking") == 0) {
        test_notify_table_locking();
    } else {
        std::fprintf(stderr, "unknown case: %s\n", c);
        return 2;
    }
    return 0;
}
