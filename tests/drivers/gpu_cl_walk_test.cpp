#include "v3d_cl_walk.hpp"
#include "v3d_jobs.h"
#include <cassert>
#include <cstring>

using namespace malum::v3d;

static_assert(int{kWhereTileLists} == int{MALUM_WHERE_TILE_LISTS} &&
              int{kWhereOther} == MALUM_WHERE_COUNT - 1);
static_assert(cl_packet_length(kClSupertileCoordinates) == 3 && cl_packet_length(kClRenderingModeCfg) == 9);
static_assert(cl_packet_length(29) == 13 && cl_packet_length(30) == 13 && cl_packet_length(24) == 0);
static_assert(cl_packet_length(0x80) == 0 && cl_packet_length(0xff) == 0);

namespace {

// Packs the packets mfv3d_job.c emits for a small general pass, byte by byte as
// drivers/v3d71/metal/v3d_packet_v71_pack.h lays them out.
struct List {
    uint8_t b[1024];
    uint32_t n;

    void op(uint8_t o) { b[n++] = o; }
    void u8(uint32_t v) { b[n++] = static_cast<uint8_t>(v); }
    void u32(uint32_t v) {
        for (int i = 0; i < 4; ++i)
            u8(v >> (8 * i));
    }
    void zeros(uint32_t k) {
        while (k--)
            u8(0);
    }
};

constexpr uint32_t kRcl = 0x25a30000u, kGeneric = 0x25b00040u, kGenericEnd = 0x25b00068u;
constexpr uint32_t kQma = 0x26000000u, kQms = 0x83000u;

// 204x204 px, 32x32 tiles: 7x7 tiles, one per supertile
void build_rcl(List &l) {
    l.op(121); // COMMON: 2 RTs, sub id 0, log2 tile 2 x 2 (32 px)
    l.u8((2 - 1) << 4);
    l.u8(204);
    l.u8(0);
    l.u8(204);
    l.u8(0);
    l.u8(0x40);
    l.u8((2u << 4) | ((2u & 1u) << 7));
    l.u8(2u >> 1);
    for (int rt = 0; rt < 2; ++rt) { // RENDER_TARGET_PART1
        l.op(121);
        l.u8(1 | (rt << 4));
        l.zeros(7);
    }
    l.op(121); // ZS_CLEAR_VALUES
    l.u8(2);
    l.zeros(7);
    l.op(126); // TILE_LIST_INITIAL_BLOCK_SIZE
    l.u8(0x02);
    l.op(123); // MULTICORE_RENDERING_TILE_LIST_SET_BASE
    l.u32(kQma);
    l.op(122); // MULTICORE_RENDERING_SUPERTILE_CFG: 1x1 supertiles, 7x7 of them, 7x7 tiles
    l.u8(0);
    l.u8(0);
    l.u8(7);
    l.u8(7);
    l.u8(7);
    l.u8((7u >> 8) | ((7u & 0xfu) << 4));
    l.u8(7u >> 4);
    l.u8(0);
    for (int i = 0; i < 2; ++i) { // GFXH-1742: two dummy tiles
        l.op(124);
        l.zeros(3);
        l.op(26);
        l.op(29);
        l.zeros(12);
        if (i == 0) l.op(25);
        l.op(27);
    }
    l.op(19);
    l.op(20); // START_ADDRESS_OF_GENERIC_TILE_LIST
    l.u32(kGeneric);
    l.u32(kGenericEnd);
    for (uint32_t y = 0; y < 7; ++y)
        for (uint32_t x = 0; x < 7; ++x) {
            l.op(23);
            l.u8(x);
            l.u8(y);
        }
    l.op(13);
}

void walk_and_layout() {
    List l{};
    build_rcl(l);
    uint32_t packets = 0, coords = 0;
    const uint32_t end = cl_walk(l.b, l.n, [&](const ClPacket &p) {
        assert(p.length);
        ++packets;
        coords += p.op == kClSupertileCoordinates;
    });
    assert(end == l.n && coords == 49);
    const RclLayout r = rcl_layout(l.b, l.n);
    assert(r.ended && r.walked == l.n && r.packets == packets);
    assert(r.width == 204 && r.height == 204 && r.render_targets == 2);
    assert(r.tile_w == 32 && r.tile_h == 32);
    assert(r.tiles_x == 7 && r.tiles_y == 7 && r.st_w == 1 && r.st_h == 1);
    assert(r.frame_st_w == 7 && r.frame_st_h == 7);
    assert(r.supertiles == 49 && r.first_col == 0 && r.first_row == 0 && r.last_col == 6 && r.last_row == 6);
    assert(r.lists == 1 && r.list_start[0] == kGeneric && r.list_end[0] == kGenericEnd);
    assert(r.bases == 1 && r.base[0] == kQma);

    // A packet's middle byte belongs to it; a stop past the end is reported as such.
    const ClPacket mid = cl_packet_at(l.b, l.n, 10);
    assert(mid.offset == 9 && mid.op == 121 && mid.length == 9);
    const ClPacket past = cl_packet_at(l.b, l.n, l.n + 5);
    assert(past.length == 0);
}

void tile_sizes() {
    // 64x32 tiles: log2 width 3, log2 height 2; 16x8: 1 and 0
    for (uint32_t w = 0; w < 4; ++w)
        for (uint32_t h = 0; h < 4; ++h) {
            uint8_t b[9] = {121, 0, 1, 0, 1, 0, 0, 0, 0};
            b[7] = static_cast<uint8_t>((w << 4) | ((h & 1u) << 7));
            b[8] = static_cast<uint8_t>(h >> 1);
            const RclLayout r = rcl_layout(b, 9);
            assert(r.tile_w == (8u << w) && r.tile_h == (8u << h));
        }
    // A render-target configuration (sub id 1) is not the common one.
    uint8_t rt[9] = {121, 1, 0xff, 0xff, 0xff, 0xff, 0, 0x30, 0};
    assert(rcl_layout(rt, 9).width == 0);
}

void places() {
    List l{};
    build_rcl(l);
    const RclLayout r = rcl_layout(l.b, l.n);
    const uint32_t rcl_end = kRcl + l.n;

    ClPlace p = place_cl_address(kRcl + 0xf0, kRcl, rcl_end, r, kQma, kQms);
    assert(p.where == kWhereRcl && p.offset == 0xf0);
    p = place_cl_address(rcl_end, kRcl, rcl_end, r, kQma, kQms); // all of it read
    assert(p.where == kWhereRcl && p.offset == l.n);
    p = place_cl_address(rcl_end + 1, kRcl, rcl_end, r, kQma, kQms);
    assert(p.where == kWhereUnknown);
    p = place_cl_address(kRcl, kRcl, kRcl, r, kQma, kQms); // no RCL
    assert(p.where == kWhereUnknown);
    p = place_cl_address(kGeneric + 0x1f, kRcl, rcl_end, r, kQma, kQms);
    assert(p.where == kWhereGeneric && p.offset == 0x1f && p.list == 0);
    p = place_cl_address(kGenericEnd, kRcl, rcl_end, r, kQma, kQms); // end is exclusive
    assert(p.where == kWhereUnknown);
    // tile 9 of a 7-wide frame is (2, 1)
    p = place_cl_address(kQma + 9 * 64 + 0x1f, kRcl, rcl_end, r, kQma, kQms);
    assert(p.where == kWhereTileLists && p.initial && p.tile == 9 && p.tile_x == 2 && p.tile_y == 1);
    assert(p.offset == 9 * 64 + 0x1f);
    p = place_cl_address(kQma + 49 * 64, kRcl, rcl_end, r, kQma, kQms);
    assert(p.where == kWhereTileLists && !p.initial);
    p = place_cl_address(kQma + kQms, kRcl, rcl_end, r, kQma, kQms);
    assert(p.where == kWhereUnknown);
    p = place_cl_address(kQma, kRcl, rcl_end, r, kQma, 0);
    assert(p.where == kWhereUnknown);
}

void text() {
    List g{};
    g.op(125); // the generic list of a pass with one loaded target
    g.op(30);
    g.zeros(12);
    g.op(26);
    g.op(56);
    g.u8(2);
    g.op(54);
    g.zeros(4);
    g.op(21);
    g.u8(0);
    g.op(29);
    g.zeros(12);
    g.op(27);
    g.op(18);
    char buf[256];
    format_cl_ops(g.b, g.n, 0, buf, sizeof buf);
    assert(!strcmp(buf, "0:7d 1:1e e:1a f:38 11:36 16:15 18:1d 25:1b 26:12"));
    format_cl_ops(g.b, g.n, 0x16, buf, sizeof buf);
    assert(!strcmp(buf, "16:15 18:1d 25:1b 26:12"));

    List l{};
    build_rcl(l);
    format_cl_ops(l.b, l.n, 0x60, buf, sizeof buf);
    assert(strstr(buf, ":17x49 ") && strstr(buf, ":d") == buf + strlen(buf) - 2);

    // An unknown opcode ends the walk with a '?'; a packet cut short too.
    const uint8_t odd[] = {19, 0x80, 19};
    format_cl_ops(odd, sizeof odd, 0, buf, sizeof buf);
    assert(!strcmp(buf, "0:13 1:80?"));
    const uint8_t cut[] = {19, 20, 1, 2};
    format_cl_ops(cut, sizeof cut, 0, buf, sizeof buf);
    assert(!strcmp(buf, "0:13 1:14?"));

    // Output that does not fit is cut, never overrun.
    char small[8];
    memset(small, 'z', sizeof small);
    const uint32_t len = format_cl_ops(l.b, l.n, 0, small, sizeof small);
    assert(len == 7 && small[7] == 0);

    const uint8_t bytes[] = {0x00, 0x1f, 0xa5};
    format_cl_bytes(bytes, 3, 1, buf, sizeof buf);
    assert(!strcmp(buf, "00|1f a5"));
    format_cl_bytes(bytes, 3, 3, buf, sizeof buf);
    assert(!strcmp(buf, "00 1f a5"));

    TextOut o{buf, sizeof buf, 0};
    o.hex(0);
    o.put(' ');
    o.hex(0x25a3015fu);
    o.put(' ');
    o.dec(4294967295u);
    assert(!strcmp(buf, "0 25a3015f 4294967295"));
}

void names() {
    for (unsigned w = 0; w < MALUM_WHERE_COUNT; ++w)
        assert(strcmp(malum_fail_where(w), "?") != 0);
    assert(!strcmp(malum_fail_where(MALUM_WHERE_COUNT), "?"));
    assert(!strcmp(malum_fail_where(MALUM_WHERE_TILE_LISTS), "binned tile lists"));
    // the place travels in flag bits the other flags leave free
    static_assert((MALUM_FAILF_BLOCKED >> MALUM_FAILF_WHERE_SHIFT) == 0);
    static_assert(((MALUM_FAILF_WHERE_MASK << MALUM_FAILF_WHERE_SHIFT) & 0xffff0000u) == 0);
}

} // namespace

int main() {
    walk_and_layout();
    tile_sizes();
    places();
    text();
    names();
    return 0;
}
