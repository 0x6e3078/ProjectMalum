// SPDX-License-Identifier: MIT
#include "hdptx_rk3588.hpp"
#include "rk3588_hdmi_hw.hpp"
#include "rk3588_pointer.hpp"
#include "rk3588_scanout.hpp"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using namespace malum::rk3588_hdmi;
#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                             \
            std::abort();                                                                                    \
        }                                                                                                    \
    } while (false)

struct Registers {
    enum Kind { system, tx, masked_bank, pmu, vop } kind;
    uint32_t r[0x8300 / 4]{};
    uint8_t edid[1024]{};
    unsigned elapsed = 0, transfers = 0, disconnect_at = 0;
    unsigned singles = 0, next = 0, clock_after = 0;
    enum Burst { good, early, refused, stuck } burst = good; // what a DDC read of 16 bytes does
    bool cleared = false;
    bool fail_repair = false, fail_idle = false, timeout = false, nack = false;
    uint32_t active = 0;
    bool load = false;

    explicit Registers(Kind k) : kind(k) {}
    uint32_t &at(uint32_t off) {
        CHECK(off % 4 == 0 && off < sizeof(r));
        return r[off / 4];
    }
    void delay_us(uint32_t us) {
        elapsed += us;
        CHECK(elapsed <= 500000);
        if (kind == tx && clock_after && elapsed >= clock_after) at(0xb8) = 36911;
    }
    uint32_t read(uint32_t off) {
        if (kind == system && disconnect_at && !--disconnect_at) at(0x384) = 0;
        return at(off);
    }
    void write(uint32_t off, uint32_t v) {
        if (kind == system || kind == masked_bank || kind == pmu ||
            (kind == vop && (off == 0xa0 || off == 0xa4 || off == 0))) {
            const auto mask = v >> 16;
            CHECK(mask);
            at(off) = (at(off) & ~mask) | (v & mask);
        } else
            at(off) = v;
        if (kind == pmu) {
            if (off == 0x8150 && !(at(off) & 10) && (at(0x8208) & 5) == 5 && !fail_repair)
                at(0x8290) = 5 << 16;
            if (off == 0x810c || off == 0x8110) {
                CHECK(at(0x8290) == 5 << 16);
                if (!fail_idle) at(0x8118) = at(0x8120) = at(0x810c) | (at(0x8110) << 16);
            }
        }
        if (kind == vop) {
            if (off == 0xa4 && (at(off) & 1)) at(0xa8) = 0;
            if (!off && (at(0) & 0x8001) == 0x8001) load = true;
        }
        if (kind != tx) return;
        CHECK(off < 0xb00 || off >= 0xc00 || at(0xb8)); // the board aborts without the video clock
        if (off == 0x3028) at(0x3020) &= ~v;
        if (off == 0xec && (v & 1)) cleared = true;
        if (off != 0xf4 || !(v & 31)) return;
        unsigned addr = (v >> 12) & 255;
        if (v & 16) {
            CHECK((at(0xf8) & 127) == 0x30);
            addr += (at(0xf8) >> 7) * 256;
        }
        CHECK(!at(0x3020) && at(0x3024) == 5 && (v & 31) == (addr < 256 ? 4 : 16));
        CHECK(((v >> 5) & 127) == 0x50 && addr < sizeof(edid));
        const unsigned bytes = ((v >> 20) & 15) + 1;
        if (bytes == 16) {
            if (!transfers) next = 0;
            ++transfers;
        } else {
            CHECK(bytes == 1);
            if (cleared) next = (next - 1) / 128 * 128; // the block that failed, from its start
            CHECK(cleared || singles);
            cleared = false;
            ++singles;
        }
        CHECK(addr == next);
        next += bytes;
        const bool whole = bytes == 1 || burst == good;
        if (timeout || (!whole && burst == stuck)) return;
        at(0x3020) = nack || (!whole && burst == refused) ? 5 : 1;
        for (unsigned i = 0; i < 16; i += 4) {
            auto &data = at(0x10c + i);
            data = 0xee00ee01; // left over from before, with a wrong checksum
            for (unsigned j = 0; j < 4 && whole; ++j)
                if (i + j < bytes) {
                    data &= ~(255u << (8 * j));
                    data |= uint32_t(edid[addr + i + j]) << (8 * j);
                }
        }
    }
    bool window_shown() {
        // Neither the background (Part 2 p.937) nor the window's MMU bypass (p.955) may be on. Measured on the
        // board: with either one the window's reads stop after a few lines.
        return !(at(0xc2c) >> 31) && !(at(0x1808) & 4);
    }
    int shift_right() {
        // Part 2 pp.812-13: Esmart 14, the wait set for it and 17 for the last mixer. Two less for each mixer
        // after the one where VP0 leaves. A cycle of the overlay has two pixels, as in Vop2PostConfig.
        const int from_window = 14 + int(at(0x6f8) & 255) + 17 - 2 * (7 - int(at(0x608) & 7));
        return 2 * (from_window - int(at(0x6e0) >> 24));
    }
    void frame() {
        CHECK(kind == vop);
        if (at(0xc00) & (1u << 31)) return;
        if (load) {
            CHECK((at(0x1810) & 63) == 1 && at(0x181c) == 1920);
            if (window_shown()) active = at(0x1814);
            load = false;
        }
        if (at(0xa0) & 1) at(0xa8) |= 1;
    }
};

void checksum(uint8_t *e) {
    unsigned sum = 0;
    for (unsigned i = 0; i < 127; i++)
        sum += e[i];
    e[127] = static_cast<uint8_t>(-sum);
}

void connection() {
    Registers sys(Registers::system), ioc(Registers::masked_bank), tx(Registers::tx);
    Hotplug hpd{};
    ioc.at(0x8c) = 0xa903;
    pins(ioc, sys);
    CHECK(ioc.at(0x8c) == 0x5903 && ioc.at(0x90) == 5 && ioc.at(0x24) == 0x50 && sys.at(0x31c) == 0x1000);
    CHECK(read_edid(tx, sys, hpd) == Edid::disconnected && !tx.elapsed && !tx.transfers);
    sys.at(0x384) = 1 << 16;
    for (unsigned i = 1; i < 7; ++i)
        tx.edid[i] = 255;
    tx.edid[126] = 2;
    checksum(tx.edid);
    auto *cta = tx.edid + 256;
    cta[0] = 2;
    cta[1] = 3;
    cta[2] = 6;
    cta[4] = 0x41;
    cta[5] = 0x90;
    checksum(cta);
    CHECK(read_edid(tx, sys, hpd) == Edid::advertised && tx.transfers == 24 && !tx.singles);
    CHECK(!tx.at(0xf4) && !tx.at(0x3024) && !tx.at(0x3020));
    tx.transfers = 0;
    cta[4] = 0x42;
    checksum(cta);
    CHECK(read_edid(tx, sys, hpd) == Edid::invalid);
    tx.transfers = 0;
    tx.edid[126] = 0;
    checksum(tx.edid);
    CHECK(read_edid(tx, sys, hpd) == Edid::absent);
    constexpr uint8_t dtd[] = {2, 58, 128, 24, 113, 56, 45, 64, 88, 44, 69, 0, 0, 0, 0, 0, 0, 30};
    for (unsigned i = 0; i < 18; ++i)
        tx.edid[54 + i] = dtd[i];
    tx.transfers = 0;
    CHECK(read_edid(tx, sys, hpd) == Edid::invalid);
    checksum(tx.edid);
    tx.transfers = 0;
    CHECK(read_edid(tx, sys, hpd) == Edid::advertised);
    tx.edid[71] |= 128;
    checksum(tx.edid);
    tx.transfers = 0;
    CHECK(read_edid(tx, sys, hpd) == Edid::absent);
    tx.transfers = 0;
    tx.nack = true;
    CHECK(read_edid(tx, sys, hpd) == Edid::nack);
    tx.transfers = 0;
    tx.nack = false;
    tx.timeout = true;
    sys.disconnect_at = 3;
    CHECK(read_edid(tx, sys, hpd) == Edid::disconnected && tx.elapsed == 50);
    sys.at(0x384) = 1 << 16;
    tx.transfers = 0;
    tx.elapsed = 0;
    CHECK(read_edid(tx, sys, hpd) == Edid::timeout && tx.elapsed == 500000);
    tx.elapsed = 0;
    // Without the video clock nothing may be written, and the wait ends.
    CHECK(!video_packets(tx) && tx.elapsed == 20000 && !tx.at(0xaa8) && !tx.at(0xbe4));
    tx.elapsed = 0;
    tx.clock_after = 300; // as measured, it comes when VP0 runs
    tx.at(0x8e0) = 0;
    tx.at(0x864) = 0x155;
    tx.at(0x968) = 16;
    CHECK(video_packets(tx) && tx.elapsed == 300);
    CHECK(tx.at(0x8e0) == 1); // pixels past the HDCP 2 block, Part 2 p.2688
    CHECK(tx.at(0x864) == 0x255 && !tx.at(0x968) && tx.at(0xaac) == 2);
    unsigned sum = 0x82;
    for (unsigned i = 0xbe0; i <= 0xbf0; i += 4)
        for (unsigned j = 0; j < 32; j += 8)
            sum += (tx.at(i) >> j) & 255;
    CHECK(!(sum & 255) && tx.at(0xbe8) == 16 && tx.at(0xaa8) == 0x2008);
}

void edid_by_bytes() {
    for (auto how : {Registers::early, Registers::refused, Registers::stuck}) {
        Registers sys(Registers::system), tx(Registers::tx);
        Hotplug hpd{};
        sys.at(0x384) = 1 << 16;
        for (unsigned i = 1; i < 7; ++i)
            tx.edid[i] = 255;
        tx.edid[126] = 2;
        checksum(tx.edid);
        auto *cta = tx.edid + 256;
        cta[0] = 2;
        cta[1] = 3;
        cta[2] = 6;
        cta[4] = 0x41;
        cta[5] = 0x90;
        checksum(cta);
        tx.burst = how;
        CHECK(read_edid(tx, sys, hpd) == Edid::advertised && tx.singles == 3 * 128);
        CHECK(!tx.at(0xf4) && !tx.at(0x3024) && !tx.at(0x3020) && tx.elapsed <= 60000);
        // Unplugged is no reason to read again.
        tx.transfers = tx.singles = tx.elapsed = 0;
        tx.burst = Registers::stuck;
        sys.disconnect_at = 3;
        CHECK(read_edid(tx, sys, hpd) == Edid::disconnected && !tx.singles);
    }
}

void hotplug() {
    Registers sys(Registers::system), tx(Registers::tx);
    Hotplug strict{}, optional{true};
    CHECK(!strict.present(sys) && optional.present(sys));
    tx.nack = true;
    CHECK(read_edid(tx, sys, strict) == Edid::disconnected && !tx.transfers);
    CHECK(read_edid(tx, sys, optional) == Edid::nack && tx.transfers == 1);
    sys.at(0x384) = 0x1e0240; // only bit 16 is the level
    CHECK(!strict.present(sys) && optional.present(sys) && !optional.seen);
    sys.at(0x384) = 1 << 16;
    CHECK(strict.present(sys) && optional.present(sys));
    sys.at(0x384) = 0;
    CHECK(!strict.present(sys) && !optional.present(sys)); // it worked once, so this is unplugged
    CHECK(read_edid(tx, sys, optional) == Edid::disconnected);
}

struct Setting {
    unsigned reg, value;
};

void pipeline() {
    Registers cru(Registers::masked_bank), pmu(Registers::pmu), v(Registers::vop), vo(Registers::masked_bank),
        grf(Registers::masked_bank);
    pmu.at(0x8180) = 1 << 28;
    CHECK(power_up(pmu, cru) == Power::parent && !pmu.elapsed);
    pmu.at(0x8180) = 0;
    pmu.at(0x8150) = 10;
    pmu.at(0x810c) = 0x6000;
    pmu.at(0x8110) = 0x41;
    pmu.at(0x8118) = pmu.at(0x8120) = 0x416000;
    pmu.fail_repair = true;
    CHECK(power_up(pmu, cru) == Power::repair && pmu.elapsed == 20000);
    pmu.fail_repair = false;
    pmu.fail_idle = true;
    CHECK(power_up(pmu, cru) == Power::idle && pmu.elapsed == 40000);
    pmu.fail_idle = false;
    CHECK(power_up(pmu, cru) == Power::ready && cru.at(0xad0) == 0x2000);
    route(vo, grf);
    CHECK(grf.at(8) == 2 && vo.at(0xc) == 0xe50);
    constexpr unsigned base = 0x41000000;
    CHECK(scan(v, cru, pmu, base) == Power::smart && !v.at(0x1810));
    pmu.at(0x8294) = pmu.at(0x820c);
    // Reset values can differ from the manual's: 0xc2c as measured, the others made up.
    v.at(0xc2c) = 0xa0080200;
    for (unsigned r : {0x1800, 0x1830, 0x1834, 0x1a00, 0x1a30, 0x1a34})
        v.at(r) = 0x22;
    v.at(0x1804) = v.at(0x1a04) = 0x9550b0a8;
    v.at(0x1808) = v.at(0x1a08) = 0x158;
    CHECK(scan(v, cru, pmu, base) == Power::ready);
    CHECK(!cru.at(0xad0) && cru.at(0x4c0) == 128);
    CHECK(v.at(0xc48) == (2200u << 16 | 44) && v.at(0xc50) == (1125u << 16 | 5));
    CHECK(v.at(0xc4c) == (192u << 16 | 2112) && v.at(0xc54) == (41u << 16 | 1121));
    CHECK(v.at(0x1a14) == base + 0x7f0000 && v.at(0x1a1c) == 128 && (v.at(0x604) & 255) == 0x32);
    CHECK(!(v.at(0xc2c) >> 31));                                     // no background over the windows
    CHECK(v.at(0x1808) == 0x158 && v.at(0x1a08) == 0x158);           // AXI_CTRL left alone
    CHECK(v.at(0x1804) == 0x1550b0a8 && v.at(0x1a04) == 0x1550d0c8); // read IDs, not mirrored
    CHECK(!v.at(0x1800) && !v.at(0x1a00));                           // no color conversion
    CHECK(v.at(0x1830) == 0x44 && v.at(0x1a30) == 0x44);             // windows not scaled
    CHECK(!v.at(0x1834) && !v.at(0x1a34));
    CHECK((v.at(0x6f8) & 0xffff) == 0x1717 && !v.shift_right()); // was 24 pixels
    CHECK(v.at(0xc30) == (((v.at(0x6e0) >> 24) + 959) << 16 | 44));
    CHECK(!v.active);
    // Each of the two reasons for the missing picture is enough by itself.
    for (auto [reg, bad] : {Setting{0xc2c, 0xa0080200}, Setting{0x1808, 4}}) {
        auto broken = v;
        broken.at(reg) = bad;
        broken.frame();
        CHECK(!broken.active);
    }
    v.frame();
    CHECK(v.active == base && v.at(0xa8));
    Scanout s{};
    s.pending = true;
    v.write(0x1814, base + kBankBytes);
    v.write(0, kLoad);
    v.write(kFsClear, masked(1, 1));
    CHECK(!(v.read(kFsStatus) & 1) && v.active == base);
    CHECK(s.wait_for_frame(39999, 39) && !s.wait_for_frame(40000, 40) && !s.wait_for_frame(0, 0));
    v.frame();
    CHECK((v.read(kFsStatus) & 1) && v.active == base + kBankBytes);
    s.observe();
    CHECK(s.front == 1 && !s.pending);
    s.observe();
    CHECK(s.front == 1); // no flip, no change
}

void swaps() {
    Receipts r{};
    CHECK(r.begin() == 1 && !r.begin() && !r.claim(0x100000001ULL) && r.claim(1));
    CHECK(!r.ready(1, 1));
    r.complete();
    CHECK(r.ready(1, 1) && r.begin() == 2 && r.claim(2) && !r.ready(2, 0x80000001));
    CHECK(r.begin() == 3 && r.claim(3));
    r.complete();
    CHECK(!r.ready(1, 1) && r.ready(1, 0x80000001));
    static uint32_t image[kFrameBytes / 4 + 1];
    image[kFrameBytes / 4] = 42;
    pattern(image, false);
    CHECK(image[kFrameBytes / 4 - 1] == 0xff000000);
    pattern(image, true);
    constexpr uint32_t expected[] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00,
                                     0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (unsigned i = 0; i < 8; ++i)
        CHECK(image[120 + 240 * i] == expected[i]);
    CHECK(image[kFrameBytes / 4 - 1] == 0xffffffff && image[kFrameBytes / 4] == 42);
    Layer main{true, image, kMode.width, {0, 0, 1920, 1080}, {0, 0, 1920, 1080}};
    // Masks as the 26B131 library fills them: layers, a background color, unused layers off.
    CHECK(supported(3, 0) && supported(0, 0) && supported(0x80000001, 0x80000000));
    CHECK(supported(0x8000000f, 0x8000000e));
    CHECK(!supported(4, 0) && !supported(0x80000009, 0x80000000) && !supported(0x10, 0x10));
    CHECK(background_pixel(0xff332211) == 0xff112233);
    uint64_t matrix[kColorMatrixBytes / 8]{1};
    CHECK(leaves_colors_alone(matrix));
    matrix[0] = 0;
    CHECK(!leaves_colors_alone(matrix)); // black
    matrix[4] = matrix[8] = matrix[12] = 1ULL << 32;
    CHECK(leaves_colors_alone(matrix));
    matrix[15] = 1;
    CHECK(!leaves_colors_alone(matrix));
    CHECK(main.valid(1920, 1080, kFrameBytes, false) && !main.valid(1920, 1080, kFrameBytes - 1, false));
    main.from.x = INT32_MAX;
    CHECK(!main.valid(1920, 1080, kFrameBytes, false));
    uint32_t pixels[] = {0, 0x80ff0000};
    Layer p{true, pixels, 2, {0, 0, 2, 1}, {-1, 0, 2, 1}};
    CHECK(p.valid(2, 1, 8, true));
    bool changed = false;
    CHECK(!draw_pointer(image, p, changed) && image[0] == 0x80800000 && !image[1] && changed);
    p.to.y = 500;
    changed = false;
    CHECK(draw_pointer(image, p, changed) == 500u << 16 && !changed); // moved, same image
    p.to = {1918, 1079, 2, 1};
    CHECK(draw_pointer(image, p, changed) == (952u << 16 | 1792) && image[128 * 128 - 1] == 0x80800000 &&
          changed);
    p.to.x = INT32_MIN;
    draw_pointer(image, p, changed);
    CHECK(!image[128 * 128 - 1]);
    p.to = {0, 0, 129, 1};
    CHECK(p.valid(2, 1, 8, true));
    draw_pointer(image, p, changed); // cut at the window's edge
    CHECK(!image[0] && image[127] == 0x80800000 && !image[128]);
    p.to.width = 4097;
    CHECK(!p.valid(2, 1, 8, true));
    static uint32_t copy[128 * 128];
    PointerSource source{copy};
    p.to = {5, 5, 2, 1};
    CHECK(!source.keep(p) && source.keep(p));
    p.to.x = 1792;
    CHECK(source.keep(p)); // only moved
    pixels[1] ^= 1;
    CHECK(!source.keep(p) && source.keep(p));
    p.to.x = 1793;
    CHECK(!source.keep(p)); // cut at the screen's edge, so the next one inside is drawn again
    p.to.x = 0;
    CHECK(!source.keep(p) && source.keep(p));
}
static void desktop_swaps() {
    Desktop d{};
    CHECK(!d.newer(0));
    const auto first = d.begin_swap();
    CHECK(!d.reserve(0));
    auto next = d.begin_swap();
    d.end_swap(first, 42);
    CHECK(!d.newer(0) && !d.reserve(first));
    d.end_swap(next, 43);
    d.end_swap(first, 42);
    CHECK(d.newer(first) && !d.newer(next) && d.surface == 43);
    const auto ticket = d.reserve(next);
    CHECK(ticket && !d.reserve(0) && d.current(ticket));
    d.invalidate();
    CHECK(!d.newer(0) && !d.current(ticket) && !d.reserve(0));
    d.held = 0;
    next = d.begin_swap();
    d.invalidate();
    d.end_swap(next, 44);
    CHECK(!d.newer(0) && !d.reserve(next));
    d.end_swap(d.begin_swap(), 0);
    CHECK(!d.newer(0) && d.reserve(0));
}

static void frame_times() {
    static_assert(kFrameNs == 16666666);
    CHECK(next_frame(100, 10, 100) == 110); // the flip can't show at the start that has just passed
    CHECK(next_frame(100, 10, 109) == 110 && next_frame(100, 10, 135) == 140);
    CHECK(next_frame(0, 10, 7) == 7 && next_frame(100, 10, 99) == 99); // no frame start yet, or one meanwhile
}

static void desktop_offers() {
    using State = Offer::State;
    Desktop d{};
    Offer mine{};
    auto swap = d.begin_offer(7, mine);
    CHECK(d.newer(0) && d.unclaimed(swap) && !d.unclaimed(swap - 1) && mine.state == State::open);
    auto ticket = d.reserve(swap);
    CHECK(ticket && !d.unclaimed(swap) && d.answers(ticket));
    CHECK(d.reply(State::shown, 5) && mine.state == State::shown && mine.ticks == 5 && !d.reply(State::gone));
    d.held = 0;

    // Nothing of a declined frame can be taken any more.
    Offer other{};
    swap = d.begin_offer(8, other);
    CHECK(d.reply(State::declined) && other.state == State::declined && !d.newer(0) && !d.reserve(swap));
    CHECK(mine.state == State::shown);

    // A declined frame must not be copied after a power cycle or a direct flip.
    d.invalidate();
    CHECK(d.swap != swap);
    mine = {};
    swap = d.begin_offer(9, mine);
    CHECK(!d.reserve(0) && d.unclaimed(swap));
    CHECK(d.reply(State::declined));
    ticket = d.reserve(0);
    CHECK(ticket && d.swap != swap);
    d.held = 0;

    // A ticket for no particular swap says nothing about this offer.
    mine = {};
    ticket = d.reserve(0);
    d.begin_offer(9, mine);
    CHECK(ticket && !d.answers(ticket) && mine.state == State::open);
    d.reply(State::gone);
    d.held = 0;

    // Out of time while the GPU still has the bank.
    mine = {};
    ticket = d.reserve(d.begin_offer(10, mine));
    CHECK(d.current(ticket));
    d.abandon();
    d.reply(State::declined);
    CHECK(d.held == ticket && !d.current(ticket) && !d.answers(ticket) && !d.reserve(0));
}

int main() {
    desktop_swaps();
    desktop_offers();
    frame_times();
    rk3588_hdptx::Pll pll{};
    CHECK(rk3588_hdptx::pll_for(kMode.pclk_hz / 1000, pll) == rk3588_hdptx::Error::kOk);
    connection();
    edid_by_bytes();
    hotplug();
    pipeline();
    swaps();
}
